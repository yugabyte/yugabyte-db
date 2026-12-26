package org.yb.pgsql;

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_BITMAP_AND;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_BITMAP_INDEX_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_BITMAP_OR;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_INDEX_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_INDEX_ONLY_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_SEQ_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_YB_BATCHED_NESTED_LOOP;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_YB_BITMAP_TABLE_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.PLAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.getExplainOutput;
import static org.yb.pgsql.ExplainAnalyzeUtils.getExplainTotalCost;
import static org.yb.pgsql.ExplainAnalyzeUtils.testExplain;
import static org.yb.pgsql.ExplainAnalyzeUtils.testExplainDebug;

import com.google.gson.JsonElement;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;

import java.sql.Connection;
import java.sql.Statement;
import java.util.Map;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.ExplainAnalyzeUtils.Cost;
import org.yb.pgsql.ExplainAnalyzeUtils.MetricsCheckerBuilder;
import org.yb.pgsql.ExplainAnalyzeUtils.PlanCheckerBuilder;
import org.yb.pgsql.ExplainAnalyzeUtils.TopLevelCheckerBuilder;
import org.yb.util.RequiresReleaseBuild;
import org.yb.util.json.Checkers;
import org.yb.util.json.JsonUtil;
import org.yb.util.json.ObjectChecker;
import org.yb.util.json.ValueChecker;

@RunWith(value=YBTestRunner.class)
public class TestPgCostModelSeekNextEstimation extends BasePgSQLTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgCostModelSeekNextEstimation.class);

  private static final String DATABASE_NAME = "colocated_db";
  private static final String T1_NAME = "t1";
  private static final String T1_INDEX_NAME = T1_NAME + "_pkey";
  private static final String T2_NAME = "t2";
  private static final String T2_INDEX_NAME = T2_NAME + "_pkey";
  private static final String T3_NAME = "t3";
  private static final String T3_INDEX_NAME = T3_NAME + "_pkey";
  private static final String T4_NAME = "t4";
  private static final String T4_INDEX_NAME = T4_NAME + "_pkey";
  private static final String T2_NO_PKEY_NAME = "t2_no_pkey";
  private static final String T2_NO_PKEY_SINDEX_K1_NAME = "t2_i_k1";
  private static final String T2_NO_PKEY_SINDEX_K2_NAME = "t2_i_k2";
  private static final String T4_NO_PKEY_NAME = "t4_no_pkey";
  private static final String T4_NO_PKEY_SINDEX_3_NAME = "t4_i_3";
  private static final String T_NO_PKEY_NAME = "t_no_pkey";
  private static final String T_K1_INDEX_NAME = "t_k1_idx";
  private static final String T_K2_INDEX_NAME = "t_k2_idx";
  private static final double SEEK_FAULT_TOLERANCE_OFFSET = 1;
  private static final double SEEK_FAULT_TOLERANCE_RATE = 0.2;
  // The estimate is deterministic, so it is checked with a much tighter band than the measured
  // count whenever the two are decoupled.
  private static final double SEEK_ESTIMATE_TOLERANCE_RATE = 0.02;
  private static final double NEXT_PREV_FAULT_TOLERANCE_OFFSET = 2;
  private static final double NEXT_PREV_FAULT_TOLERANCE_RATE = 0.5;
  private static final double NEXT_PREV_LOWER_BOUND_FACTOR = 1 - NEXT_PREV_FAULT_TOLERANCE_RATE;
  private static final double NEXT_PREV_UPPER_BOUND_FACTOR = 1 + NEXT_PREV_FAULT_TOLERANCE_RATE;
  private static final String METRIC_NUM_DB_SEEK = "rocksdb_number_db_seek";
  private static final String METRIC_NUM_DB_NEXT = "rocksdb_number_db_next";

  private static final String T5_NAME = "t5";
  private static final String T5_K1_INDEX_NAME = "t5_k1_idx";
  private static final String T5_K2_INDEX_NAME = "t5_k2_idx";

  private Connection connection2;

  private static TopLevelCheckerBuilder makeTopLevelBuilder() {
    return JsonUtil.makeCheckerBuilder(TopLevelCheckerBuilder.class, false);
  }

  private static PlanCheckerBuilder makePlanBuilder() {
    return JsonUtil.makeCheckerBuilder(PlanCheckerBuilder.class, false);
  }

  private static MetricsCheckerBuilder makeMetricsBuilder() {
    return JsonUtil.makeCheckerBuilder(MetricsCheckerBuilder.class, false);
  }

  private ValueChecker<Double> expectedSeeksRange(double expected_seeks) {
    return expectedSeeksRange(expected_seeks, SEEK_FAULT_TOLERANCE_RATE);
  }

  private ValueChecker<Double> expectedSeeksRange(double expected_seeks, double tolerance_rate) {
    double expected_lower_bound = expected_seeks * (1 - tolerance_rate)
        - SEEK_FAULT_TOLERANCE_OFFSET;
    double expected_upper_bound = expected_seeks * (1 + tolerance_rate)
        + SEEK_FAULT_TOLERANCE_OFFSET;
    return Checkers.closed(expected_lower_bound, expected_upper_bound);
  }

  private ValueChecker<Double> expectedNextsOrPrevsRange(double expected_nexts_or_prevs) {
    double expected_lower_bound = expected_nexts_or_prevs * NEXT_PREV_LOWER_BOUND_FACTOR
        - NEXT_PREV_FAULT_TOLERANCE_OFFSET;
    double expected_upper_bound = expected_nexts_or_prevs * NEXT_PREV_UPPER_BOUND_FACTOR
        + NEXT_PREV_FAULT_TOLERANCE_OFFSET;
    return Checkers.closed(expected_lower_bound, expected_upper_bound);
  }

  // If expected_roundtrips==0, then the checker will verify the actual value
  // is exactly 0. If non-zero, then the actual value should be in the range 1 to
  // max Double (so the checker is only verifying the value is non-zero).
  private ValueChecker<Double> expectedRoundtripsRange(double expected_roundtrips) {

    ValueChecker<Double> checker;

    if (expected_roundtrips == 0)
    {
      checker = Checkers.closed(0.0d, 0.0d);
    }
    else
    {
      checker = Checkers.closed(1.0, Integer.MAX_VALUE);
    }

    return checker;
  }

  private void testSeekAndNextEstimationIndexScanHelper(
      Statement stmt, String query,
      String table_name, String index_name,
      double expected_seeks,
      double expected_nexts,
      double expected_index_roundtrips,
      double expected_table_roundtrips,
      Integer expected_docdb_result_width) throws Exception {
    testSeekAndNextEstimationIndexScanHelper(stmt, query, table_name, index_name,
        NODE_INDEX_SCAN, expected_seeks, expected_nexts, expected_index_roundtrips,
        expected_table_roundtrips,expected_docdb_result_width);
  }

  private void testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(
    Statement stmt, String query,
    String table_name, String index_name,
    double expected_seeks,
    double expected_nexts,
    double expected_index_roundtrips,
    double expected_table_roundtrips,
    Integer expected_docdb_result_width) throws Exception {
  testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt, query, table_name, index_name,
      NODE_INDEX_SCAN, expected_seeks, expected_nexts, expected_index_roundtrips,
      expected_table_roundtrips, expected_docdb_result_width);
}

  private void testSeekAndNextEstimationIndexOnlyScanHelper(
      Statement stmt, String query,
      String table_name, String index_name,
      double expected_seeks,
      double expected_nexts,
      double expected_index_roundtrips,
      double expected_table_roundtrips,
      Integer expected_docdb_result_width) throws Exception {
    testSeekAndNextEstimationIndexScanHelper(stmt, query, table_name, index_name,
        NODE_INDEX_ONLY_SCAN, expected_seeks, expected_nexts, expected_index_roundtrips,
        expected_table_roundtrips,expected_docdb_result_width);
  }

  private void testSeekAndNextEstimationIndexOnlyScanHelper_IgnoreActualResults(
    Statement stmt, String query,
    String table_name, String index_name,
    double expected_seeks,
    double expected_nexts,
    double expected_index_roundtrips,
    double expected_table_roundtrips,
    Integer expected_docdb_result_width) throws Exception {
  testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt, query, table_name, index_name,
      NODE_INDEX_ONLY_SCAN, expected_seeks, expected_nexts, expected_index_roundtrips,
      expected_table_roundtrips,expected_docdb_result_width);
}

  private void WarmupCatalogCache(Statement stmt, String query) throws Exception {
      testExplainDebug(stmt, query, null);
  }

  private void testSeekAndNextEstimationIndexScanHelper(
      Statement stmt, String query,
      String table_name, String index_name,
      String node_type,
      double expected_seeks,
      double expected_nexts,
      double expected_index_roundtrips,
      double expected_table_roundtrips,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(node_type)
                  .relationName(table_name)
                  .indexName(index_name)
// TODO(#28919): Fix cost model to take into account changes in DocDB seek/next behaviour made by
// https://github.com/yugabyte/yugabyte-db/issues/28618 and uncomment this line:
//                   .estimatedSeeks(expectedSeeksRange(expected_seeks))
                  .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedIndexRoundtrips(expectedRoundtripsRange(expected_index_roundtrips))
                  .estimatedTableRoundtrips(expectedRoundtripsRange(expected_table_roundtrips))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .readMetrics(makeMetricsBuilder()
                    .metric(METRIC_NUM_DB_SEEK, expectedSeeksRange(expected_seeks))
                    .metric(METRIC_NUM_DB_NEXT, expectedNextsOrPrevsRange(expected_nexts))
                    .build())
                  .totalCost(Checkers.greater(0))
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private ObjectChecker makeBitmapIndexScanChecker(
      String index_name,
      double expected_seeks,
      double expected_nexts) {
    return makePlanBuilder()
      .nodeType(NODE_BITMAP_INDEX_SCAN)
      .indexName(index_name)
      .estimatedSeeks(expectedSeeksRange(expected_seeks))
      .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
      .readMetrics(makeMetricsBuilder()
        .metric(METRIC_NUM_DB_SEEK, expectedSeeksRange(expected_seeks))
        .metric(METRIC_NUM_DB_NEXT, expectedNextsOrPrevsRange(expected_nexts))
        .build())
      .build();
  }

  private ObjectChecker makeBitmapIndexScanChecker_IgnoreActualResults(
      String index_name,
      double expected_seeks,
      double expected_nexts,
      double expected_index_roundtrips) {
    return makePlanBuilder()
      .nodeType(NODE_BITMAP_INDEX_SCAN)
      .indexName(index_name)
      .estimatedSeeks(expectedSeeksRange(expected_seeks))
      .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
      .estimatedTableRoundtrips(JsonUtil.absenceCheckerOnNull(null))
      .estimatedIndexRoundtrips(expectedRoundtripsRange(expected_index_roundtrips))
      .build();
  }

  private void testSeekAndNextEstimationBitmapScanHelper(
      Statement stmt, String query,
      String table_name,
      double expected_seeks,
      double expected_nexts,
      Integer expected_docdb_result_width,
      ObjectChecker bitmap_index_checker) throws Exception {
    testSeekAndNextEstimationBitmapScanHelper(stmt, query, table_name, expected_seeks,
        expected_seeks, expected_nexts, expected_docdb_result_width, bitmap_index_checker);
  }

  // TODO(#28919): Fix cost model to take into account the seeks DocDB saves by using nexts
  // instead, and drop expected_actual_seeks, which decouples the measured seek count from the
  // estimate while the model does not account for those savings.
  private void testSeekAndNextEstimationBitmapScanHelper(
      Statement stmt, String query,
      String table_name,
      double expected_seeks,
      double expected_actual_seeks,
      double expected_nexts,
      Integer expected_docdb_result_width,
      ObjectChecker bitmap_index_checker) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_YB_BITMAP_TABLE_SCAN)
                  .relationName(table_name)
                  .estimatedSeeks(expected_actual_seeks == expected_seeks
                      ? expectedSeeksRange(expected_seeks)
                      : expectedSeeksRange(expected_seeks, SEEK_ESTIMATE_TOLERANCE_RATE))
// TODO(#28919): Fix cost model to take into account changes in DocDB seek/next behaviour made by
// https://github.com/yugabyte/yugabyte-db/issues/28616 and uncomment this line:
//                   .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .readMetrics(makeMetricsBuilder()
                    .metric(METRIC_NUM_DB_SEEK, expectedSeeksRange(expected_actual_seeks))
                    .metric(METRIC_NUM_DB_NEXT, expectedNextsOrPrevsRange(expected_nexts))
                    .build())
                  .plans(bitmap_index_checker)
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(
      Statement stmt, String query,
      String table_name,
      double expected_seeks,
      double expected_nexts,
      Integer expected_docdb_result_width,
      ObjectChecker bitmap_index_checker) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_YB_BITMAP_TABLE_SCAN)
                  .relationName(table_name)
                  .estimatedSeeks(expectedSeeksRange(expected_seeks))
                  .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .totalCost(Checkers.greater(0))
                  .plans(bitmap_index_checker)
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(
      Statement stmt, String query,
      String table_name, String index_name,
      String node_type,
      double expected_seeks,
      double expected_nexts,
      double expected_index_roundtrips,
      double expected_table_roundtrips,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(node_type)
                  .relationName(table_name)
                  .indexName(index_name)
                  .estimatedSeeks(expectedSeeksRange(expected_seeks))
                  .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedIndexRoundtrips(expectedRoundtripsRange(expected_index_roundtrips))
                  .estimatedTableRoundtrips(expectedRoundtripsRange(expected_table_roundtrips))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .totalCost(Checkers.greater(0))
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testSeekAndNextEstimationSeqScanHelper(
      Statement stmt, String query,
      String table_name, double expected_seeks,
      double expected_nexts,
      double expected_table_roundtrips,
      long expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_SEQ_SCAN)
                  .relationName(table_name)
                  .estimatedSeeks(expectedSeeksRange(expected_seeks))
                  .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedIndexRoundtrips(expectedRoundtripsRange(0))
                  .estimatedTableRoundtrips(expectedRoundtripsRange(expected_table_roundtrips))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .readMetrics(makeMetricsBuilder()
                    .metric(METRIC_NUM_DB_NEXT, expectedNextsOrPrevsRange(expected_nexts))
                    .metric(METRIC_NUM_DB_SEEK, expectedSeeksRange(expected_seeks))
                    .build())
                  .totalCost(Checkers.greater(0))
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testSeekAndNextEstimationSeqScanHelper_IgnoreActualResults(
      Statement stmt, String query,
      String table_name, double expected_seeks,
      double expected_nexts,
      double expected_table_roundtrips,
      long expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_SEQ_SCAN)
                  .relationName(table_name)
                  .estimatedSeeks(expectedSeeksRange(expected_seeks))
                  .estimatedNexts(expectedNextsOrPrevsRange(expected_nexts))
                  .estimatedTableRoundtrips(expectedRoundtripsRange(expected_table_roundtrips))
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .totalCost(Checkers.greater(0))
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testSeekAndNextEstimationJoinHelper_IgnoreActualResults(
      Statement stmt, String query,
      String join_type,
      String outer_table_name, String outer_table_scan_type,
      double outer_expected_seeks, double outer_expected_nexts,
      String inner_table_name, String inner_table_scan_type,
      double inner_expected_seeks, double inner_expected_nexts) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(join_type)
                  .plans(
                      makePlanBuilder()
                          .relationName(outer_table_name)
                          .nodeType(outer_table_scan_type)
                          .estimatedSeeks(expectedSeeksRange(outer_expected_seeks))
                          .estimatedNexts(expectedNextsOrPrevsRange(outer_expected_nexts))
                          .totalCost(Checkers.greater(0))
                          .build(),
                      makePlanBuilder()
                          .relationName(inner_table_name)
                          .nodeType(inner_table_scan_type)
                          .estimatedSeeks(expectedSeeksRange(inner_expected_seeks))
                          .estimatedNexts(expectedNextsOrPrevsRange(inner_expected_nexts))
                          .totalCost(Checkers.greater(0))
                          .build())
                      .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  @Before
  public void setUp() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format("CREATE DATABASE %s WITH COLOCATION = true", DATABASE_NAME));
    }
    // If --ysql_enable_relcache_init_optimization=false, then connection2 is the first
    // connection to the test database and it needs to take care of buliding the relinit
    // file. As part of that it will preload a set of catalog tables.
    // If --ysql_enable_relcache_init_optimization=true, then connection2 will be
    // the second connection to the test database because there will be an internal
    // connection comes first which takes care of building the relinit file. In this
    // case connection2 will only preload a few core catalog tables.
    // Because the test result depends upon some catalog caches beyond the core catalog
    // tables being preloaded, we use catalog cache warmup to make up the difference
    // (see WarmupCatalogCache).
    Connection tmpConnection = getConnectionBuilder().withDatabase(DATABASE_NAME).connect();

    this.connection2 = getConnectionBuilder().withDatabase(DATABASE_NAME).connect();

    try (Statement stmt = connection2.createStatement()) {
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, PRIMARY KEY (k1 ASC))", T1_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1 FROM generate_series(1, 20) s1",
                                 T1_NAME));
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT, PRIMARY KEY (k1 ASC, k2 "
                                 + "ASC))", T2_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2 FROM generate_series(1, 20) s1, "
                                 + "generate_series(1, 20) s2", T2_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2 FROM %s", T2_NAME, T2_NAME));
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT, k3 INT,"
                                 + "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))", T3_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2, s3 FROM "
        + "generate_series(1, 20) s1, generate_series(1, 20) s2, generate_series(1, 20) s3"
                                 , T3_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2, k3 FROM %s",
        T3_NAME, T3_NAME));
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT, k3 INT, k4 INT, "
        + "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC))", T4_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2, s3, s4 FROM "
        + "generate_series(1, 20) s1, generate_series(1, 20) s2, generate_series(1, 20) s3, "
        + "generate_series(1, 20) s4", T4_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2, k3, k4 FROM %s",
        T4_NAME, T4_NAME));
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT)",
        T2_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE INDEX %s on %s (k1 ASC)",
        T2_NO_PKEY_SINDEX_K1_NAME, T2_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE INDEX %s on %s (k2 ASC)",
        T2_NO_PKEY_SINDEX_K2_NAME, T2_NO_PKEY_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2 FROM "
        + "generate_series(1, 20) s1, generate_series(1, 20) s2", T2_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2 FROM %s",
        T2_NO_PKEY_NAME, T2_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT, k3 INT, k4 INT)",
        T4_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE INDEX %s on %s (k1 ASC, k2 ASC, k3 ASC)",
        T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2, s3, s4 FROM "
        + "generate_series(1, 20) s1, generate_series(1, 20) s2, generate_series(1, 20) s3, "
        + "generate_series(1, 20) s4", T4_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2, k3, k4 FROM %s",
        T4_NO_PKEY_NAME, T4_NO_PKEY_NAME));
      // Create a non-colocated table.
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT) "
        + "WITH (colocation = false)", T5_NAME));
      stmt.execute(String.format("CREATE INDEX %s on %s (k1 ASC)",
        T5_K1_INDEX_NAME, T5_NAME));
      stmt.execute(String.format("CREATE INDEX %s on %s (k2 ASC)",
        T5_K2_INDEX_NAME, T5_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT k1, k2 FROM %s",
        T5_NAME, T2_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE STATISTICS %s_stx ON k1, k2 FROM %s",
        T5_NAME, T5_NAME));
      stmt.execute(String.format("ANALYZE %s, %s, %s, %s, %s, %s, %s;",
        T1_NAME, T2_NAME, T3_NAME, T4_NAME, T4_NO_PKEY_NAME, T2_NO_PKEY_NAME, T5_NAME));
      stmt.execute("SET yb_enable_optimizer_statistics = true");
      stmt.execute("SET yb_enable_base_scans_cost_model = true");
      stmt.execute("SET yb_bnl_batch_size = 1024");
      stmt.execute("SET enable_bitmapscan = true");
      stmt.execute("SET yb_enable_bitmapscan = true");
    }
  }

  @After
  public void tearDown() throws Exception {
    if (connection2 != null && !connection2.isClosed()) {
      connection2.close();
    }
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_analyze_dump_metrics", "true");
    flagMap.put("ysql_enable_packed_row", "true");
    flagMap.put("ysql_enable_packed_row_for_colocated_table", "true");
    // Disable auto analyze for CBO seek and next metrics test.
    flagMap.put("ysql_enable_auto_analyze", "false");
    flagMap.put("vmodule", "transaction=2");
    return flagMap;
  }

  // This test is to test our cost-model estimated num of seeks and nexts.
  // If this test fails due to the difference between expected num and actual num,
  // then there might be some new non-trivial changes in DocDB.
  // In this case, we should update our cost model to reflect DocDB changes.
  // If this test fails due to the difference between expected num and estimated num,
  // then there might be a regression introduced in cost model estimations.
  // Testcases are from TAQO seek-next-estimation workload in the order of simple_in, complex_in,
  // first_col_range, last_col_range, complex_range, complex_mix.
  // Extra tests are added as well.
  // Expected seeks and nexts are hardcoded values based on DocDB actual seek and next counts
  // in Nov/2023.
  @Test
  public void testSeekNextEstimationIndexScan() throws Exception {
    // (DB-12674) Allow tests to run in round-robin allocation mode when
    // using a pool of warmed up connections to allow for deterministic results.
    setConnMgrWarmupModeAndRestartCluster(ConnectionManagerWarmupMode.ROUND_ROBIN);
    boolean isConnMgr = isTestRunningWithConnectionManager();
    if (isConnMgr) {
      setUp();
    }
    try (Statement stmt = this.connection2.createStatement()) {
      String query = String.format("/*+IndexScan(%s)*/ SELECT * "
          + "FROM %s WHERE k1 IN (4, 8)", T1_NAME, T1_NAME);
      WarmupCatalogCache(stmt, query);
      testExplainDebug(stmt, query, null);
      // Warmup all backends in round-robin mode when Connection Manager is enabled.
      if (isConnMgrWarmupRoundRobinMode()) {
        for (int i = 0; i < CONN_MGR_WARMUP_BACKEND_COUNT - 1; i++) {
          WarmupCatalogCache(stmt, query);
        }
      }
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8)", T1_NAME, T1_NAME),
        T1_NAME, T1_INDEX_NAME, 2, 4, 1, 0, 5);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12)", T1_NAME, T1_NAME),
        T1_NAME, T1_INDEX_NAME, 3, 7, 1, 0, 5);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T1_NAME, T1_NAME),
        T1_NAME, T1_INDEX_NAME, 4, 10, 1, 0, 5);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 4, 86, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 101, 280, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12) AND k4 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 6007, 16808, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16) AND k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 6505, 17804, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) AND k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 22, 6440, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T1_NAME, T1_NAME),
        T1_NAME, T1_INDEX_NAME, 1, 10, 1, 0, 5);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 1, 200, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T3_NAME, T3_NAME),
        T3_NAME, T3_INDEX_NAME, 5, 4000, 1, 0, 15);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 79, 80000, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 41, 280, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T3_NAME, T3_NAME),
        T3_NAME, T3_INDEX_NAME, 804, 5600, 1, 0, 15);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k4 >= 4 and k4 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 16079, 112000, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 879, 81600, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 120, 80000, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 440, 40800, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 = 4 and k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 5, 1606, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) and k2 = 4", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 5, 1606, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 IN (4, 8, 12, 16) and k4 = 4", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 2002, 4000, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 5 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 5, 8, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 6 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 10, 18, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, T2_INDEX_NAME, 50, 98, 1, 0, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 7 and k3 IN (4, 8, 12, 16)", T3_NAME, T3_NAME),
        T3_NAME, T3_INDEX_NAME, 301, 600, 1, 0, 15);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 7 and k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 4844, 9680, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 35, 32037, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k2 >= 4", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 129, 115744, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 76, 68084, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 59, 40077, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 100, 68132, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10) AND k2 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 22, 6436, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k3 >= 4", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 453, 116392, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 440, 40839, 1, 0, 20);
      testSeekAndNextEstimationIndexScanHelper(stmt, String.format("/*+IndexScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, T4_INDEX_NAME, 747, 69426, 1, 0, 20);

      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 >= 4 AND k3 >= 4",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 452, 116394, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 >= 4 AND k3 = 4",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 686, 8168, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 >= 4 AND k3 IN (4, 8, 12)",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 1379, 23141, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 = 4 AND k3 IN (4, 8, 12)",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 81, 1363, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 IN (4, 8, 12) AND k3 IN (4, 8, 12)",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 246, 4091, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 IN (4, 8, 12) AND k3 >= 4",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 82, 20547, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format("/*+IndexOnlyScan(%s %s)*/ SELECT k2 FROM %s "
          + "WHERE k1 IN (4, 8, 12) AND k3 = 4",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 124, 1389, 1, 0, 5);
      testSeekAndNextEstimationIndexOnlyScanHelper(stmt,
        String.format(" SELECT k2 FROM %s "
          + "WHERE k1 = 4 AND k3 = 4",
          T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, T4_NO_PKEY_NAME),
        T4_NO_PKEY_NAME, T4_NO_PKEY_SINDEX_3_NAME, 40, 482, 1, 0, 5);

      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k1 = 4",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, 21, 60, 0, 1, 10);
        testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k1 >= 4",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, 341, 700, 0, 1, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k1 IN (4, 8, 12)",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K1_NAME, 65, 146, 0, 1, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k2 = 4",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, 19, 62, 0, 1, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k2 >= 4",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, 339, 702, 0, 1, 10);
      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s WHERE k2 IN (4, 8, 12)",
          T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, T2_NO_PKEY_NAME),
        T2_NO_PKEY_NAME, T2_NO_PKEY_SINDEX_K2_NAME, 61, 146, 0, 1, 10);
      // Try a non-colocated table with a secondary index.
      testSeekAndNextEstimationIndexScanHelper(stmt,
        String.format("/*+IndexScan(%s %s)*/ SELECT * FROM %s "
        + "WHERE k1 < 10 /* t5 query 1 */", T5_NAME, T5_K1_INDEX_NAME, T5_NAME),
        T5_NAME, T5_K1_INDEX_NAME, 120, 384, 1, 1, 10);
    }
  }

  @Test
  @RequiresReleaseBuild // BitmapScan has much fewer nexts in fastdebug (#22052)
  public void testSeekNextEstimationBitmapScan() throws Exception {

    // (DB-12674) Allow tests to run in round-robin allocation mode when
    // using a pool of warmed up connections to allow for deterministic results.
    setConnMgrWarmupModeAndRestartCluster(ConnectionManagerWarmupMode.ROUND_ROBIN);
    boolean isConnMgr = isTestRunningWithConnectionManager();
    if (isConnMgr) {
      setUp();
    }
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("SET work_mem TO '1GB'"); /* avoid getting close to work_mem */
      String query = String.format("/*+BitmapScan(%s)*/ SELECT * "
          + "FROM %s WHERE k1 IN (4, 8)", T1_NAME, T1_NAME);
      WarmupCatalogCache(stmt, query);
      // Warmup all backends in round-robin mode when Connection Manager is enabled.
      if (isConnMgrWarmupRoundRobinMode()) {
        for (int i = 0; i < CONN_MGR_WARMUP_BACKEND_COUNT - 1; i++) {
          WarmupCatalogCache(stmt, query);
        }
      }
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8)", T1_NAME, T1_NAME),
        T1_NAME, 2, 4, 5, makeBitmapIndexScanChecker(T1_INDEX_NAME, 2, 4));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12)", T1_NAME, T1_NAME),
        T1_NAME, 3, 7, 5, makeBitmapIndexScanChecker(T1_INDEX_NAME, 3, 7));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T1_NAME, T1_NAME),
        T1_NAME, 4, 10, 5, makeBitmapIndexScanChecker(T1_INDEX_NAME, 4, 10));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 80, 100, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 4, 86));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 80, 100, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 101, 280));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12) AND k4 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 4800, 4900, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 6007, 16808));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16) AND k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, 4800, 4900, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 6505, 17804));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) AND k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 6400, 6540, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 22, 6436));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T1_NAME, T1_NAME),
        T1_NAME, 10, 10, 5, makeBitmapIndexScanChecker(T1_INDEX_NAME, 1, 10));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T2_NAME, T2_NAME),
        T2_NAME, 200, 220, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 1, 200));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T3_NAME, T3_NAME),
        T3_NAME, 4000, 4080, 15, makeBitmapIndexScanChecker(T3_INDEX_NAME, 4, 4000));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T4_NAME, T4_NAME),
        T4_NAME, 80000, 81580, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 79, 80000));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T2_NAME, T2_NAME),
        T2_NAME, 200, 220, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 41, 280));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T3_NAME, T3_NAME),
        T3_NAME, 4000, 4080, 15, makeBitmapIndexScanChecker(T3_INDEX_NAME, 804, 5600));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k4 >= 4 and k4 < 14", T4_NAME, T4_NAME),
        T4_NAME, 80000, 81580, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 16079, 112000));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 80000, 81580, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 879, 81600));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 80000, 81580, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 120, 80000));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40000, 40800, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 440, 40800));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 = 4 and k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 1600, 1640, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 5, 1606));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) and k2 = 4", T4_NAME, T4_NAME),
        T4_NAME, 1600, 1640, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 5, 1606));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 IN (4, 8, 12, 16) and k4 = 4", T4_NAME, T4_NAME),
        T4_NAME, 1600, 1640, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 2002, 4000));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 5 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 4, 12, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 5, 8));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 6 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 8, 24, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 10, 18));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 40, 120, 10, makeBitmapIndexScanChecker(T2_INDEX_NAME, 50, 98));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 7 and k3 IN (4, 8, 12, 16)", T3_NAME, T3_NAME),
        T3_NAME, 240, 260, 15, makeBitmapIndexScanChecker(T3_INDEX_NAME, 301, 600));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 7 and k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, 3600, 3680, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 4844, 9680));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, 32000, 32640, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 35, 32037));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4", T4_NAME, T4_NAME),
        T4_NAME, 68000, 69340, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 76, 68084));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40000, 40802, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 59, 40077));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 68000, 69340, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 100, 68132));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10) AND k2 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, 6400, 6450, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 22, 6436));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40000, 40800, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 440, 40839));
      testSeekAndNextEstimationBitmapScanHelper(stmt, String.format("/*+BitmapScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 68000, 69340, 20, makeBitmapIndexScanChecker(T4_INDEX_NAME, 747, 69426));
      stmt.execute("RESET work_mem");
    }
  }

  @Test
  public void testSeekNextEstimationBitmapScanWithOr() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      final String query = "/*+ BitmapScan(t) */ SELECT * FROM %s AS t WHERE %s";
      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T2_NAME, "k1 IN (4, 8, 12) OR k2 IN (4, 8, 12)"),
        T2_NAME, 111, 111, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_INDEX_NAME, 3, 66, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_INDEX_NAME, 80, 160, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T2_NAME, "k1 < 2 OR k2 < 4"),
        T2_NAME, 77, 77, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_INDEX_NAME, 1, 20, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_INDEX_NAME, 20, 100, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 IN (4, 8, 12) OR k2 IN (4, 8, 12)"),
        T4_NAME, 44430, 44387, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 26, 24000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 86, 24000, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 IN (4, 8, 12) OR k3 IN (4, 8, 12)"),
        T4_NAME, 44353, 44310, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 26, 24000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 1600, 24000, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 IN (4, 8, 12) OR k4 IN (4, 8, 12)"),
        T4_NAME, 44185, 44142, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 26, 24000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 32000, 88250, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 < 2 OR k2 < 4"),
        T4_NAME, 30906, 30876, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 8, 8000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 43, 24000, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 < 2 OR k3 < 4"),
        T4_NAME, 31078, 31048, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 8, 8000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 400, 24000, 1)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T4_NAME, "k1 < 2 OR k4 < 4"),
        T4_NAME, 30382, 30353, 20,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 8, 8000, 1),
          makeBitmapIndexScanChecker_IgnoreActualResults(T4_INDEX_NAME, 8000, 40000, 1)).build());

      // Secondary index on both colocated and non-colocated table.
      // Use smaller fetch size to see effects of the pagination estimates.
      stmt.execute("set yb_fetch_row_limit = 0");
      stmt.execute("set yb_fetch_size_limit = 512");

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T2_NO_PKEY_NAME, "k1 <= 4 OR k2 IN (1, 5, 10, 15, 20)"),
        T2_NO_PKEY_NAME, 160, 160, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_NO_PKEY_SINDEX_K1_NAME,
                                                         8, 80, 8),
          makeBitmapIndexScanChecker_IgnoreActualResults(T2_NO_PKEY_SINDEX_K2_NAME,
                                                         14, 105, 10)).build());

      testSeekAndNextEstimationBitmapScanHelper_IgnoreActualResults(stmt,
        String.format(query, T5_NAME, "k1 <= 4 OR k2 IN (1, 5, 10, 15, 20)"),
        T5_NAME, 160, 160, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_OR).plans(
          makeBitmapIndexScanChecker_IgnoreActualResults(T5_K1_INDEX_NAME,
                                                         8, 80, 8),
          makeBitmapIndexScanChecker_IgnoreActualResults(T5_K2_INDEX_NAME,
                                                         14, 105, 10)).build());
      stmt.execute("reset yb_fetch_row_limit");
      stmt.execute("reset yb_fetch_size_limit");
    }
  }

  // There's a middle ground for queries with AND. If few rows are to be
  // selected, then it's cheap to apply remote filters. If a lot of rows are to
  // be selected, then it's pointless to gather a large portion of the table for
  // each Bitmap Index Scan under a BitmapAnd.
  @Test
  public void testSeekNextEstimationBitmapScanWithAnd() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute(String.format("CREATE TABLE %s (k1 INT, k2 INT)", T_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE INDEX %s ON %s (k1 ASC)",
                                 T_K1_INDEX_NAME, T_NO_PKEY_NAME));
      stmt.execute(String.format("CREATE INDEX %s ON %s (k2 ASC)",
                                 T_K2_INDEX_NAME, T_NO_PKEY_NAME));
      stmt.execute(String.format("INSERT INTO %s SELECT s1, s2 FROM generate_series(1, 100) s1, "
      + "generate_series(1, 100) s2", T_NO_PKEY_NAME));
      stmt.execute(String.format("ANALYZE %s", T_NO_PKEY_NAME));

      // Unlimited fetch size to minimize pagination costs discouraging multi scan node bitmap plans
      stmt.execute("SET yb_fetch_row_limit = 0");
      stmt.execute("SET yb_fetch_size_limit = 0");

      final String query = "/*+ BitmapScan(t) */ SELECT * FROM %s AS t WHERE %s";
      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 1 AND k2 <= 1"),
        T_NO_PKEY_NAME, 100, 120, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 2 AND k2 <= 2"),
        T_NO_PKEY_NAME, 200, 200, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 5 AND k2 <= 5"),
        T_NO_PKEY_NAME, 25, 75, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_AND).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 10 AND k2 <= 10"),
        T_NO_PKEY_NAME, 100, 120, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_AND).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 20 AND k2 <= 20"),
        T_NO_PKEY_NAME, 400, 420, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_AND).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 40 AND k2 <= 40"),
        T_NO_PKEY_NAME, 4080, 4000, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 80 AND k2 <= 80"),
        // TODO(#28919): The estimate is 8000, one seek per ybctid, but DocDB uses nexts instead of
        // a seek when the next ybctid is 2 or 3 rows ahead in key order, which at this 80% density
        // saves 19.2% of the seeks: 6464 = 8000 * (1 - 0.192). Gaps of 1 row are not saved because
        // of #28635, which has to land before the model is fixed.
        T_NO_PKEY_NAME, 8000, 6464, 8160, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).build());

      // If the two sets of ybctids are not similar sizes, it doesn't make sense
      // to collect both sets. Instead, we collect the smaller and filter out
      // the larger.
      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 20 AND k2 <= 40"),
        T_NO_PKEY_NAME, 2000, 2040, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).indexName(T_K1_INDEX_NAME).build());

      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, T_NO_PKEY_NAME, "k1 <= 20 AND k2 <= 10"),
        T_NO_PKEY_NAME, 1000, 1020, 10,
        makePlanBuilder().nodeType(NODE_BITMAP_INDEX_SCAN).indexName(T_K2_INDEX_NAME).build());

      stmt.execute("RESET yb_fetch_row_limit");
      stmt.execute("RESET yb_fetch_size_limit");
    }
  }

  /* These scans exceed work_mem, so their YB Bitmap Table Scan just performs a
   * sequential scan. The seeks and nexts of the Table Scan should be equivalent
   * to the seeks and nexts of the Sequential Scan.
   */
  @Test
  public void testSeekNextEstimationBitmapScanExceedingWorkMem() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      final double estimated_seeks = 114;
      final double estimated_nexts = 160112;
      final String query = "/*+ %s(t) */ SELECT * FROM %s AS t WHERE %s >= 4 AND %s >= 4";
      testSeekAndNextEstimationSeqScanHelper(stmt,
        String.format(query, "SeqScan", T4_NAME, "k1", "k2"),
        T4_NAME, estimated_seeks, estimated_nexts, 1, 20);
      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, "BitmapScan", T4_NAME, "k1", "k2"),
        T4_NAME, estimated_seeks, estimated_nexts, 20,
        makeBitmapIndexScanChecker(T4_INDEX_NAME, 129, 115744));

      testSeekAndNextEstimationSeqScanHelper(stmt,
        String.format(query, "SeqScan", T4_NAME, "k1", "k3"),
        T4_NAME, estimated_seeks, estimated_nexts, 1, 20);
      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, "BitmapScan", T4_NAME, "k1", "k3"),
        T4_NAME, estimated_seeks, estimated_nexts, 20,
        makeBitmapIndexScanChecker(T4_INDEX_NAME, 453, 116392));

      testSeekAndNextEstimationSeqScanHelper(stmt,
        String.format(query, "SeqScan", T4_NAME, "k1", "k4"),
        T4_NAME, estimated_seeks, estimated_nexts, 1, 20);
      testSeekAndNextEstimationBitmapScanHelper(stmt,
        String.format(query, "BitmapScan", T4_NAME, "k1", "k4"),
        T4_NAME, estimated_seeks, estimated_nexts, 20,
        makeBitmapIndexScanChecker(T4_INDEX_NAME, 6913, 129000));
    }
  }

  @Test
  public void testSeekNextEstimationSeqScan() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute(String.format("SET enable_indexscan=off"));
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8)", T1_NAME, T1_NAME),
        T1_NAME, 1, 19, 1, 5);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12)", T1_NAME, T1_NAME),
        T1_NAME, 1, 19, 1, 5);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T1_NAME, T1_NAME),
        T1_NAME, 1, 19, 1, 5);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12) AND k4 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 5, 160003, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 IN (4, 8, 12, 16) AND k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, 5, 160003, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) AND k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 7, 160005, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T1_NAME, T1_NAME),
        T1_NAME, 1, 19, 1, 5);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T3_NAME, T3_NAME),
        T3_NAME, 4, 8002, 1, 15);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14", T4_NAME, T4_NAME),
        T4_NAME, 79, 160077, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T3_NAME, T3_NAME),
        T3_NAME, 4, 8002, 1, 15);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k4 >= 4 and k4 < 14", T4_NAME, T4_NAME),
        T4_NAME, 79, 160077, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 79, 160077, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 79, 160077, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k3 >= 4 and k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40, 160038, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 = 4 and k2 IN (4, 8, 12, 16)", T4_NAME, T4_NAME),
        T4_NAME, 2, 160000, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (4, 8, 12, 16) and k2 = 4", T4_NAME, T4_NAME),
        T4_NAME, 2, 160000, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k3 IN (4, 8, 12, 16) and k4 = 4", T4_NAME, T4_NAME),
        T4_NAME, 2, 160000, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 5 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 6 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 14 and k2 IN (4, 8, 12, 16)", T2_NAME, T2_NAME),
        T2_NAME, 1, 399, 1, 10);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 and k1 < 7 and k3 IN (4, 8, 12, 16)", T3_NAME, T3_NAME),
        T3_NAME, 2, 8000, 1, 15);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k2 >= 4 and k2 < 7 and k4 IN (4, 8, 12)", T4_NAME, T4_NAME),
        T4_NAME, 4, 160002, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, 32, 160029, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k2 >= 4", T4_NAME, T4_NAME),
        T4_NAME, 114, 160112, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4", T4_NAME, T4_NAME),
        T4_NAME, 67, 160065, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40, 160038, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k2 >= 4 AND k2 < 14", T4_NAME, T4_NAME),
        T4_NAME, 67, 160065, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 IN (1, 4, 7, 10) AND k2 IN (1, 4, 7, 10)", T4_NAME, T4_NAME),
        T4_NAME, 5, 160003, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k3 >= 4", T4_NAME, T4_NAME),
        T4_NAME, 114, 160112, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k1 < 14 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 40, 160038, 1, 20);
      testSeekAndNextEstimationSeqScanHelper(stmt, String.format("/*+SeqScan(%s)*/ SELECT * "
        + "FROM %s WHERE k1 >= 4 AND k3 >= 4 AND k3 < 14", T4_NAME, T4_NAME),
        T4_NAME, 67, 160065, 1, 20);
    }
  }

  @Test
  public void testSeekNextEstimationStorageIndexFilters() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE test (k1 INT, v1 INT)");
      stmt.execute("CREATE INDEX test_index_k1 ON test (k1 ASC)");
      stmt.execute("CREATE INDEX test_index_k1_v1 ON test (k1 ASC) INCLUDE (v1)");
      stmt.execute("INSERT INTO test (SELECT s, s FROM generate_series(1, 100000) s)");
      stmt.execute("ANALYZE test");

      /* All rows matching the filter on k1 will be seeked in the base table, and the filter on v1
       * will be applied on the base table.
       */
      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(test test_index_k1) */ SELECT * FROM test WHERE k1 > 50000 and v1 > 80000",
        "test", "test_index_k1", 50049, 101028, 0, 10, 10);

      /* The filter on v1 will be executed on the included column in test_index_k1_v1. As a result,
       * fewer seeks will be needed on the base table.
       */
      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(test test_index_k1_v1) */ SELECT * FROM test WHERE k1 > 50000 and v1 > 80000",
        "test", "test_index_k1_v1", 10000, 50000, 0, 10, 10);
    }
  }

  @Test
  public void testSeekNextEstimationSeekForwardOptimization() throws Exception {
    try (Statement stmt = this.connection2.createStatement()) {
      /*
       * Seek Forward Optimization is a technique used in DocDB to avoid
       * expensive seeks. Before seeking for the next key, we try to find the
       * it in the subsequent few keys by performing cheaper next operations.
       * Only if the key is not found, we seek to it. The number of nexts
       * performed is determined by the max_nexts_to_avoid_seek yb-master flag.
       *
       * In the cost model, we assume that the seek forward optimization does
       * not yield any benefits. We may be able to improve this in the future.
       * Github issue #25902 tracks this enhancement.
       *
       * For each of the following queries, the cost model estimates the same
       * number of seeks and nexts, but actual seeks are much less if the
       * keys are close to one another. When the keys are far apart, the
       * estimated seeks and nexts match the actual seeks and nexts.
       */
      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k2 IN (4, 5, 6, 7)",
        T4_NAME, T4_INDEX_NAME, 132, 32200, 1, 0, 20);

      testSeekAndNextEstimationIndexScanHelper(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k2 IN (4, 6, 8, 10)",
        T4_NAME, T4_INDEX_NAME, 132, 32200, 1, 0, 20);

      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k4 IN (4, 5, 6, 7)",
        T4_NAME, T4_INDEX_NAME, 40031, 80000, 1, 0, 20);

      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k4 IN (4, 6, 8, 10)",
        T4_NAME, T4_INDEX_NAME, 40031, 80000, 1, 0, 20);

      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k4 IN (4, 7, 10, 13)",
        T4_NAME, T4_INDEX_NAME, 40031, 80000, 1, 0, 20);

      testSeekAndNextEstimationIndexScanHelper(stmt,
        "/*+IndexScan(t4)*/ SELECT * FROM t4 WHERE k4 IN (4, 8, 12, 16)",
        T4_NAME, T4_INDEX_NAME, 40031, 80000, 1, 0, 20);
    }
  }

  @Test
  public void testSeekNextEstimation25862IntegerOverflow() throws Exception {
    /*
     * #25862 : Estimated seeks and nexts value can overflow in a large table
     *
     * This test case checks that estimated seeks and nexts values do not overflow
     * when the table has a large number of rows.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_25862 (k1 INT, v1 INT, PRIMARY KEY (k1 ASC))");
      stmt.execute("CREATE INDEX t_25862_idx on t_25862 (v1 ASC)");
      /* Simluate a large table by setting reltuples in pg_class to 4B rows. */
      stmt.execute("SET yb_non_ddl_txn_for_sys_tables_allowed = ON");
      stmt.execute("UPDATE pg_class SET reltuples=4000000000 WHERE relname LIKE '%t_25862%'");
      stmt.execute("UPDATE pg_yb_catalog_version SET current_version=current_version+1 "
        + "WHERE db_oid=1");
      stmt.execute("SET yb_non_ddl_txn_for_sys_tables_allowed = OFF");

      stmt.execute("SET yb_enable_base_scans_cost_model = ON");

      testSeekAndNextEstimationSeqScanHelper_IgnoreActualResults(stmt,
        "/*+ SeqScan(t_25862) */ SELECT * FROM t_25862 WHERE k1 > 0",
        "t_25862", 1302084.0, 4001302082.0, 1, 2);
      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+ IndexScan(t_25862 t_25862_pkey) */ SELECT * FROM t_25862 WHERE k1 > 0",
        "t_25862", "t_25862_pkey", 1302084.0, 1333333334.0, 1, 0, 2);
      testSeekAndNextEstimationIndexScanHelper_IgnoreActualResults(stmt,
        "/*+ IndexScan(t_25862 t_25862_idx) */ SELECT * FROM t_25862 WHERE v1 > 0",
        "t_25862", "t_25862_idx", 1335937501.0, 2666666667.0, 0, 1302084.0, 2);
      testSeekAndNextEstimationIndexOnlyScanHelper_IgnoreActualResults(stmt,
        "/*+ IndexOnlyScan(t_25862 t_25862_idx) */ SELECT v1 FROM t_25862 WHERE v1 > 0",
        "t_25862", "t_25862_idx", 1302084.0, 1333333334.0, 1, 0, 1);
    }
  }

  @Test
  public void test26462SeekNextEstimationForInnerTableInBNL() throws Exception {
    /*
     * #26462 : Seeks and nexts are misestimated for Batched Nested Loop Joins
     *
     * This test checks the seek and next estimations for inner tables in
     * Batched Nested Loop Join.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t1_26462 (k1 INT, k2 INT, PRIMARY KEY (k1 ASC))");
      stmt.execute("CREATE INDEX t1_26462_idx ON t1_26462 (k1 ASC, k2 ASC)");
      stmt.execute("CREATE TABLE t2_26462 (k1 INT, k2 INT, PRIMARY KEY (k1 ASC))");
      stmt.execute("CREATE INDEX t2_26462_idx ON t2_26462 (k1 ASC, k2 ASC)");
      stmt.execute("INSERT INTO t1_26462 (SELECT s, s FROM generate_series(1, 10000) s)");
      stmt.execute("INSERT INTO t2_26462 (SELECT s, s FROM generate_series(1, 10000) s)");
      stmt.execute("ANALYZE t1_26462, t2_26462");

      stmt.execute("SET yb_enable_base_scans_cost_model=on");

      testSeekAndNextEstimationJoinHelper_IgnoreActualResults(stmt,
        "/*+ YbBatchedNL(t1_26462 t2_26462) */ SELECT * "
        + "FROM t1_26462 JOIN t2_26462 ON t1_26462.k1 = t2_26462.k1;",
        NODE_YB_BATCHED_NESTED_LOOP,
        "t1_26462", NODE_INDEX_SCAN, 10.0, 10000.0,
        "t2_26462", NODE_INDEX_SCAN, 1024.0, 2048.0);

      /*
       * A two-column key is batched as one row comparison and estimated at one
       * target per tuple of the batch: 1024 seeks and 2048 nexts in the index,
       * and a seek and a next in the table for each of the 1024 rows the batch
       * matches.  The scan walks the batch's consecutive index entries with
       * nexts, so it takes about 1000 fewer seeks and nexts than estimated.
       */
      testSeekAndNextEstimationJoinHelper_IgnoreActualResults(stmt,
        "/*+ YbBatchedNL(t1_26462 t2_26462) IndexScan(t1_26462 t1_26462_idx) "
        + "IndexScan(t2_26462 t2_26462_idx) */ SELECT * FROM t1_26462 JOIN t2_26462 "
        + "ON t1_26462.k1 = t2_26462.k1 AND t1_26462.k2 = t2_26462.k2;",
        NODE_YB_BATCHED_NESTED_LOOP,
        "t1_26462", NODE_INDEX_SCAN, 10010.0, 20000.0,
        "t2_26462", NODE_INDEX_SCAN, 2048.0, 3072.0);

      testSeekAndNextEstimationJoinHelper_IgnoreActualResults(stmt,
        "/*+ YbBatchedNL(t1_26462 t2_26462) IndexScan(t1_26462 t1_26462_idx) "
        + "IndexScan(t2_26462 t2_26462_idx) */ SELECT * FROM t1_26462 JOIN t2_26462 "
        + "ON ROW(t1_26462.k1, t1_26462.k2) = ROW(t2_26462.k1, t2_26462.k2);",
        NODE_YB_BATCHED_NESTED_LOOP,
        "t1_26462", NODE_INDEX_SCAN, 10010.0, 20000.0,
        "t2_26462", NODE_INDEX_SCAN, 2048.0, 3072.0);
    }
  }

  @Test
  public void test26463IntegerOverflowInSeekEstimationforBNL() throws Exception {
    /*
     * #26463 : Negative cost estimates for BNL due to integer overflow
     *
     * This test checks that seek and next estimations do not overflow when
     * joining large tables using Batched Nested Loop Join.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t1_26463 (k INT, PRIMARY KEY (k ASC))");
      stmt.execute("CREATE TABLE t2_26463 (k INT)");
      /* Simluate a large table by setting reltuples in pg_class */
      stmt.execute("SET yb_non_ddl_txn_for_sys_tables_allowed = ON");
      stmt.execute("UPDATE pg_class SET reltuples=1000000000 WHERE relname='t1_26463'");
      stmt.execute("UPDATE pg_class SET reltuples=100000000000 WHERE relname='t2_26463'");
      stmt.execute("UPDATE pg_yb_catalog_version SET current_version=current_version+1 "
        + "WHERE db_oid=1");
      stmt.execute("SET yb_non_ddl_txn_for_sys_tables_allowed = OFF");

      stmt.execute("SET yb_enable_base_scans_cost_model=on");

      testSeekAndNextEstimationJoinHelper_IgnoreActualResults(stmt,
        "/*+ Leading((t2_26463 t1_26463)) YbBatchedNL(t1_26463 t2_26463) */ SELECT t1_26463.k "
        + "FROM t1_26463, t2_26463 WHERE t1_26463.k = t2_26463.k;",
        NODE_YB_BATCHED_NESTED_LOOP,
        "t2_26463", NODE_SEQ_SCAN, 97656248.0, 100097654198.0,
        "t1_26463", NODE_INDEX_SCAN, 1024.0, 2048.0);
    }
  }

  // The first node of type nodeType in the plan of query, with its DEBUG estimates.  DEBUG needs
  // DIST, which needs ANALYZE, so the query runs.
  private JsonObject getPlanNode(Statement stmt, String query, String nodeType) throws Exception {
    JsonObject plan = JsonParser.parseString(getExplainOutput(stmt, query, "json",
        true /* analyze */, true /* costs */, true /* debug */, true /* dist */,
        false /* summary */, false /* timing */, false /* verbose */))
        .getAsJsonArray().get(0).getAsJsonObject().getAsJsonObject(PLAN);
    JsonObject node = findPlanNode(plan, nodeType);
    assertNotNull("No " + nodeType + " in the plan of " + query, node);
    return node;
  }

  private static JsonObject findPlanNode(JsonObject plan, String nodeType) {
    if (nodeType.equals(plan.get("Node Type").getAsString()))
      return plan;
    if (plan.has("Plans")) {
      for (JsonElement child : plan.getAsJsonArray("Plans")) {
        JsonObject node = findPlanNode(child.getAsJsonObject(), nodeType);
        if (node != null)
          return node;
      }
    }
    return null;
  }

  private void assertSameSeeksAndNexts(JsonObject expected, JsonObject actual) {
    for (String field : new String[] {"Estimated Seeks", "Estimated Nexts"}) {
      double value = expected.get(field).getAsDouble();
      assertEquals(field, value, actual.get(field).getAsDouble(),
          value * SEEK_ESTIMATE_TOLERANCE_RATE + NEXT_PREV_FAULT_TOLERANCE_OFFSET);
    }
  }

  // The bucket of value, for a bucket key computed as yb_hash_code(...) % 16.
  private int getBucket(Statement stmt, int value) throws Exception {
    try (java.sql.ResultSet rs = stmt.executeQuery("SELECT yb_hash_code(" + value + ") % 16")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  // A bucket condition that the planner derives is estimated like one that the query writes.
  // 'derivedQuery' leaves the bucket condition to the planner, and 'writtenQuery' is the same
  // query with the condition written out.  Each node type has the same seek and next estimates
  // in the two plans.
  private void assertDerivedBucketIsLikeWritten(Statement stmt, String derivedQuery,
                                                String writtenQuery,
                                                String... nodeTypes) throws Exception {
    for (String nodeType : nodeTypes) {
      stmt.execute("SET yb_enable_derived_equalities = true");
      JsonObject derived = getPlanNode(stmt, derivedQuery, nodeType);
      stmt.execute("SET yb_enable_derived_equalities = false");
      JsonObject written = getPlanNode(stmt, writtenQuery, nodeType);
      stmt.execute("RESET yb_enable_derived_equalities");
      assertSameSeeksAndNexts(derived, written);
    }
  }

  @Test
  public void test37603DerivedEqualitySelectivity() throws Exception {
    /*
     * #37603: the bucket index below is (b, c2), with b generated as yb_hash_code(c2) % 16.
     * From c2 = 7 the planner derives the condition on b.  The condition is implied by c2 = 7,
     * so the scan returns the 100 rows of c2 = 7 with or without it.  Counting its selectivity
     * again had sized the scan at 6 rows.
     *
     * The condition does change the work in the index.  With it the scan seeks into one bucket.
     * Without it the scan probes all 16.  So the estimates are not compared with and without
     * the condition.  They are compared between a derived and a written condition, which make
     * the same scan.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (id INT PRIMARY KEY, c2 INT, c3 INT, "
          + "b INT GENERATED ALWAYS AS (yb_hash_code(c2) % 16) STORED) "
          + "WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_bucket_idx ON t_37603 (b ASC, c2 ASC)");
      stmt.execute("CREATE INDEX t_37603_c3_idx ON t_37603 (c3 ASC)");
      stmt.execute("INSERT INTO t_37603 (id, c2, c3) SELECT s, s % 100, s % 500 "
          + "FROM generate_series(1, 10000) s");
      stmt.execute("CREATE TABLE t_37603_outer (x INT PRIMARY KEY) WITH (colocation = false)");
      stmt.execute("INSERT INTO t_37603_outer SELECT s FROM generate_series(1, 50) s");
      stmt.execute("ANALYZE t_37603, t_37603_outer");
      stmt.execute("SET yb_enable_bitmapscan = true");
      String bucketAndC2Is7 = "b = " + getBucket(stmt, 7) + " AND c2 = 7";
      String bucketAndC2Is9 = "b = " + getBucket(stmt, 9) + " AND c2 = 9";

      // With the bucket condition, the index scan seeks to the 100 rows of c2 = 7 in their
      // bucket.  It reads them and fetches each one from the table.
      String indexScanQuery =
          "/*+ IndexScan(t_37603 t_37603_bucket_idx) */ SELECT id FROM t_37603 WHERE ";
      JsonObject indexScan = getPlanNode(stmt, indexScanQuery + "c2 = 7", NODE_INDEX_SCAN);
      assertEquals(101, indexScan.get("Estimated Seeks").getAsDouble(), 2);
      assertEquals(200, indexScan.get("Estimated Nexts").getAsDouble(), 6);
      assertDerivedBucketIsLikeWritten(stmt, indexScanQuery + "c2 = 7",
          indexScanQuery + bucketAndC2Is7, NODE_INDEX_SCAN);

      String bitmapScanQuery =
          "/*+ BitmapScan(t_37603 t_37603_bucket_idx) */ SELECT id FROM t_37603 WHERE ";
      assertDerivedBucketIsLikeWritten(stmt, bitmapScanQuery + "c2 = 7",
          bitmapScanQuery + bucketAndC2Is7, NODE_YB_BITMAP_TABLE_SCAN, NODE_BITMAP_INDEX_SCAN);
      // Each arm of an OR derives its own bucket.  Each arm has a second condition.  Without
      // it PG turns the OR into one "c2 = ANY" condition.
      assertDerivedBucketIsLikeWritten(stmt,
          bitmapScanQuery + "(c2 = 7 AND c3 < 250) OR (c2 = 9 AND c3 >= 250)",
          bitmapScanQuery + "(" + bucketAndC2Is7 + " AND c3 < 250) OR ("
              + bucketAndC2Is9 + " AND c3 >= 250)",
          NODE_YB_BITMAP_TABLE_SCAN, NODE_BITMAP_INDEX_SCAN);
      // A batched nested loop derives the bucket from the batched join clause.  The scan then
      // seeks to each (bucket, c2) pair of the batch.  Without the bucket it skips over all 16
      // buckets for each c2 value.  So the derived bucket lowers the seeks.  It must not change
      // the rows.  The bucket of a batch tuple follows from its c2 value, so the batch has 50
      // targets with 100 rows each.  The scan seeks to each target and reads its rows, and it
      // fetches each of the 5000 rows from the table.
      String batchedJoin =
          "/*+ Leading((t_37603_outer t_37603)) YbBatchedNL(t_37603_outer t_37603) "
              + "IndexScan(t_37603 t_37603_bucket_idx) */ "
              + "SELECT t_37603.id FROM t_37603_outer JOIN t_37603 ON t_37603.c2 = t_37603_outer.x";
      stmt.execute("SET yb_enable_derived_equalities = false");
      JsonObject batchedWithout = getPlanNode(stmt, batchedJoin, NODE_INDEX_SCAN);
      stmt.execute("SET yb_enable_derived_equalities = true");
      JsonObject batchedWith = getPlanNode(stmt, batchedJoin, NODE_INDEX_SCAN);
      assertEquals(batchedWithout.get("Plan Rows").getAsDouble(),
          batchedWith.get("Plan Rows").getAsDouble(), 0);
      assertTrue(batchedWith.get("Estimated Seeks").getAsDouble()
          <= batchedWithout.get("Estimated Seeks").getAsDouble());
      assertEquals(5050, batchedWith.get("Estimated Seeks").getAsDouble(), 100);
      assertEquals(10050, batchedWith.get("Estimated Nexts").getAsDouble(), 200);

      // The issue's query: c2 = 7 matches 100 rows and c3 = 107 matches 20, so the c3 index is
      // the cheaper path.  The derived bucket condition lets the bucket scan seek into one bucket
      // instead of probing all 16, so it may only make that scan cheaper, never cheaper than the
      // c3 scan.
      String query = "SELECT id FROM t_37603 WHERE c2 = 7 AND c3 = 107";
      String bucketScan = "/*+ IndexScan(t_37603 t_37603_bucket_idx) */ " + query;
      String c3Scan = "/*+ IndexScan(t_37603 t_37603_c3_idx) */ " + query;
      stmt.execute("SET yb_enable_derived_equalities = false");
      Cost bucketCostWithout = getExplainTotalCost(stmt, bucketScan);
      stmt.execute("SET yb_enable_derived_equalities = true");
      Cost bucketCost = getExplainTotalCost(stmt, bucketScan);
      assertTrue(bucketCost.compareTo(bucketCostWithout) <= 0);
      assertTrue(getExplainTotalCost(stmt, c3Scan).compareTo(bucketCost) < 0);
      testExplain(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_INDEX_SCAN)
                  .indexName("t_37603_c3_idx")
                  .build())
              .build());
    }
  }

  @Test
  public void test37603DerivedEqualitySourceOutsideIndex() throws Exception {
    /*
     * #37603, with the bucket index (yb_hash_code(c2) % 16, c3): c2 = 7 is now a table filter,
     * not an index condition.  The derived bucket condition is what bounds the index sweep and
     * keeps its selectivity there, but the result is bounded by c2 = 7 and must not count the
     * bucket on top of it.  The result rows are paged into the table round trips: with 1 kB rows
     * and 30 kB response pages, 29 rows fit a page and the 100 result rows take 4 round trips,
     * for the index scan and the bitmap scan alike.  (The sweep of one bucket fits a single index
     * page, so it sets no higher floor.)  Counting the bucket again sized the result at 6 rows,
     * one page.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (id INT PRIMARY KEY, c2 INT, c3 INT, pad TEXT, "
          + "g INT GENERATED ALWAYS AS (c2 * 3) STORED) WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_bucket_idx ON t_37603 "
          + "((yb_hash_code(c2) % 16) ASC, c3 ASC)");
      stmt.execute("INSERT INTO t_37603 (id, c2, c3, pad) "
          + "SELECT s, s % 100, s % 500, repeat('x', 1000) FROM generate_series(1, 10000) s");
      stmt.execute("ANALYZE t_37603");
      stmt.execute("SET yb_enable_bitmapscan = true");
      stmt.execute("SET yb_fetch_row_limit = 0");
      stmt.execute("SET yb_fetch_size_limit = 30000");

      JsonObject indexScan = getPlanNode(stmt,
          "/*+ IndexScan(t_37603 t_37603_bucket_idx) */ SELECT pad FROM t_37603 WHERE c2 = 7",
          NODE_INDEX_SCAN);
      assertEquals(1, indexScan.get("Estimated Index Roundtrips").getAsDouble(), 0);
      assertEquals(4, indexScan.get("Estimated Table Roundtrips").getAsDouble(), 0);
      JsonObject bitmapScan = getPlanNode(stmt,
          "/*+ BitmapScan(t_37603 t_37603_bucket_idx) */ SELECT pad FROM t_37603 WHERE c2 = 7",
          NODE_YB_BITMAP_TABLE_SCAN);
      assertEquals(4, bitmapScan.get("Estimated Table Roundtrips").getAsDouble(), 0);

      // A generated column derives like an index expression: the index on (g, c2) with
      // g = c2 * 3 is estimated like the index on (c2 * 3, c2).
      stmt.execute("RESET yb_fetch_row_limit");
      stmt.execute("RESET yb_fetch_size_limit");
      stmt.execute("CREATE INDEX t_37603_g_idx ON t_37603 (g ASC, c2 ASC)");
      stmt.execute("CREATE INDEX t_37603_expr_idx ON t_37603 ((c2 * 3) ASC, c2 ASC)");
      stmt.execute("ANALYZE t_37603");
      assertSameSeeksAndNexts(
          getPlanNode(stmt,
              "/*+ IndexScan(t_37603 t_37603_expr_idx) */ SELECT id FROM t_37603 WHERE c2 = 7",
              NODE_INDEX_SCAN),
          getPlanNode(stmt,
              "/*+ IndexScan(t_37603 t_37603_g_idx) */ SELECT id FROM t_37603 WHERE c2 = 7",
              NODE_INDEX_SCAN));
    }
  }

  @Test
  public void test37603DerivedEqualityDistinctScan() throws Exception {
    /*
     * #37603, distinct index scan.  The model divides the selectivity of all index conditions
     * by the selectivity of the prefix.  Both must count a derived bucket condition the same
     * way.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (id INT PRIMARY KEY, c2 INT, c3 INT) "
          + "WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_bucket_idx ON t_37603 "
          + "((yb_hash_code(c2) % 16) ASC, c2 ASC, c3 ASC)");
      stmt.execute("CREATE INDEX t_37603_plain_idx ON t_37603 (c2 ASC, c3 ASC)");
      stmt.execute("CREATE INDEX t_37603_bucket_c3_idx ON t_37603 "
          + "((yb_hash_code(c2) % 16) ASC, c3 ASC, c2 ASC)");
      stmt.execute("INSERT INTO t_37603 SELECT s, s % 50, (s / 50) % 20 "
          + "FROM generate_series(0, 9999) s");
      stmt.execute("ANALYZE t_37603");
      stmt.execute("SET yb_enable_derived_saops = false");
      stmt.execute("SET yb_enable_derived_equalities = true");

      // The prefix is (bucket, c2).  c2 = 7 implies the bucket condition, so neither
      // selectivity counts it.  The scan is estimated like the one on (c2, c3), which has no
      // bucket to derive.  This case is a control.  The prefix has one group, and the estimates
      // of one group are the same when both selectivities count the bucket.
      String query = "SELECT DISTINCT c2 FROM t_37603 WHERE c2 = 7 AND c3 = 1";
      assertSameSeeksAndNexts(
          getPlanNode(stmt, "/*+ IndexScan(t_37603 t_37603_plain_idx) */ " + query,
              "Distinct Index Scan"),
          getPlanNode(stmt, "/*+ IndexScan(t_37603 t_37603_bucket_idx) */ " + query,
              "Distinct Index Scan"));

      // Here the prefix is (bucket, c3), and c2 = 7 is a condition past the prefix.  The
      // derived bucket limits the rows of the prefix to one bucket, so the prefix's selectivity
      // counts it.  The selectivity of all index conditions does not count it next to c2 = 7.
      // Every c3 value has rows with c2 = 7, so the scan returns all 20 values.  It makes
      // about three seeks for each one.  Counting the bucket in both selectivities gave 13 rows
      // and 54 seeks.
      JsonObject scan = getPlanNode(stmt, "/*+ IndexScan(t_37603 t_37603_bucket_c3_idx) */ "
          + "SELECT DISTINCT c3 FROM t_37603 WHERE c2 = 7", "Distinct Index Scan");
      assertEquals(20, scan.get("Plan Rows").getAsDouble(), 1);
      assertEquals(61, scan.get("Estimated Seeks").getAsDouble(), 3);
    }
  }

  private double getSeqScanRows(Statement stmt, String query) throws Exception {
    return getPlanNode(stmt, query, NODE_SEQ_SCAN).get("Plan Rows").getAsDouble();
  }

  private double getTopPlanRows(Statement stmt, String query) throws Exception {
    return JsonParser.parseString(getExplainOutput(stmt, query, "json",
        true /* analyze */, true /* costs */, false /* debug */, false /* dist */,
        false /* summary */, false /* timing */, false /* verbose */))
        .getAsJsonArray().get(0).getAsJsonObject().getAsJsonObject(PLAN)
        .get("Plan Rows").getAsDouble();
  }

  @Test
  public void test37603WrittenBucketConditions() throws Exception {
    /*
     * #37603: b is computed as yb_hash_code(k1) % 16.  A condition on b that the query writes
     * is implied by the condition on k1.  The planner treats it like a derived condition.  It
     * must not change an estimate.  k1 = 7 matches 100 rows.  All of them are in one bucket.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (k1 INT, k2 INT, v1 INT, "
          + "b INT GENERATED ALWAYS AS (yb_hash_code(k1) % 16) STORED, "
          + "PRIMARY KEY (k1 ASC, k2 ASC)) WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_b_k1_idx ON t_37603 (b ASC, k1 ASC)");
      stmt.execute("CREATE INDEX t_37603_k1_b_idx ON t_37603 (k1 ASC, b ASC)");
      stmt.execute("CREATE INDEX t_37603_b_mod_idx ON t_37603 ((b % 4) ASC)");
      stmt.execute("INSERT INTO t_37603 (k1, k2, v1) SELECT s % 100, s / 100, s "
          + "FROM generate_series(0, 9999) s");
      String seqScan = "/*+ SeqScan(t_37603) */ SELECT v1 FROM t_37603 WHERE ";
      String everyBucket = "b IN (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15)";

      // A list of every bucket is true for every row.  Without this fix and without
      // statistics, its selectivity is the sum of 16 default estimates.
      double rangeRows = getSeqScanRows(stmt, seqScan + "k1 > 50");
      assertEquals(rangeRows, getSeqScanRows(stmt, seqScan + everyBucket + " AND k1 > 50"), 0);

      stmt.execute("ANALYZE t_37603");
      int bucket;
      try (java.sql.ResultSet rs = stmt.executeQuery("SELECT yb_hash_code(7) % 16")) {
        assertTrue(rs.next());
        bucket = rs.getInt(1);
      }
      String otherBuckets = "b IN (" + (bucket + 1) % 16 + ", " + (bucket + 2) % 16 + ")";
      String bucketEquality = "b = " + bucket + " AND k1 = 7";
      String bucketList = "b IN (" + bucket + ", " + (bucket + 1) % 16 + ") AND k1 = 7";

      // The relation's row estimate.
      double equalityRows = getSeqScanRows(stmt, seqScan + "k1 = 7");
      assertEquals(equalityRows, getSeqScanRows(stmt, seqScan + bucketEquality), 0);
      assertEquals(equalityRows, getSeqScanRows(stmt, seqScan + bucketList), 0);
      rangeRows = getSeqScanRows(stmt, seqScan + "k1 > 50");
      assertEquals(rangeRows, getSeqScanRows(stmt, seqScan + everyBucket + " AND k1 > 50"), 0);
      // A bucket condition that the other conditions do not imply still filters rows.
      assertTrue(getSeqScanRows(stmt, seqScan + otherBuckets + " AND k1 > 50") < rangeRows / 2);
      // The value 7 is in none of these buckets, so no row passes.
      assertEquals(1, getSeqScanRows(stmt, seqScan + otherBuckets + " AND k1 = 7"), 0);
      assertEquals(1,
          getSeqScanRows(stmt, seqScan + "b = " + (bucket + 1) % 16 + " AND k1 = 7"), 0);

      // A constant of another type is converted to the type of k1 before the bucket is
      // computed.  The bucket of the bigint value 7 is not the bucket of the row.
      assertEquals(equalityRows,
          getSeqScanRows(stmt, seqScan + "b = " + bucket + " AND k1 = 7::bigint"), 0);
      assertEquals(1, getSeqScanRows(stmt,
          seqScan + "b = " + (bucket + 1) % 16 + " AND k1 = 7::bigint"), 0);
      // No int value equals this constant.  The conversion fails, and the query must still be
      // planned.
      assertEquals(1,
          getSeqScanRows(stmt, seqScan + "b = " + bucket + " AND k1 = 3000000000"), 0);
      // A record constant cannot be converted to the composite type of a column.  The query
      // must still be planned.
      stmt.execute("CREATE TYPE t_37603_pair AS (x INT, y INT)");
      stmt.execute("CREATE TABLE t_37603_composite (id INT PRIMARY KEY, k t_37603_pair) "
          + "WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_composite_idx ON t_37603_composite (((k).x) ASC)");
      stmt.execute("EXPLAIN SELECT * FROM t_37603_composite WHERE k = ROW(1, 2) AND (k).x = 1");

      // A bigint column is compared with an integer literal through a cross-type operator.
      // The literal stays an int4 constant.
      stmt.execute("CREATE TABLE t_37603_big (k1 BIGINT, k2 INT, v1 INT, "
          + "b INT GENERATED ALWAYS AS (yb_hash_code(k1) % 16) STORED, "
          + "PRIMARY KEY (k1 ASC, k2 ASC)) WITH (colocation = false)");
      stmt.execute("INSERT INTO t_37603_big (k1, k2, v1) SELECT s % 100, s / 100, s "
          + "FROM generate_series(0, 9999) s");
      stmt.execute("ANALYZE t_37603_big");
      int bigBucket;
      try (java.sql.ResultSet rs = stmt.executeQuery("SELECT yb_hash_code(7::bigint) % 16")) {
        assertTrue(rs.next());
        bigBucket = rs.getInt(1);
      }
      String bigSeqScan = "/*+ SeqScan(t_37603_big) */ SELECT v1 FROM t_37603_big WHERE ";
      assertEquals(getSeqScanRows(stmt, bigSeqScan + "k1 = 7"),
          getSeqScanRows(stmt, bigSeqScan + "b = " + bigBucket + " AND k1 = 7"), 0);
      assertEquals(1, getSeqScanRows(stmt,
          bigSeqScan + "b = " + (bigBucket + 1) % 16 + " AND k1 = 7"), 0);

      // An index expression over the bucket column is computed from k1 too, through b.  The
      // order of the conditions does not matter.
      String bucketMod = "(b % 4) = " + bucket % 4;
      assertEquals(equalityRows,
          getSeqScanRows(stmt, seqScan + "k1 = 7 AND b = " + bucket + " AND " + bucketMod), 0);
      assertEquals(equalityRows,
          getSeqScanRows(stmt, seqScan + bucketMod + " AND b = " + bucket + " AND k1 = 7"), 0);
      assertEquals(equalityRows, getSeqScanRows(stmt, seqScan + bucketMod + " AND k1 = 7"), 0);

      // A generic plan does not know the values.  The bucket parameter is expected to match
      // the k1 parameter, so the bucket condition is not counted.
      stmt.execute("SET plan_cache_mode = force_generic_plan");
      stmt.execute("PREPARE by_k1(int) AS SELECT v1 FROM t_37603 WHERE k1 = $1");
      stmt.execute("PREPARE by_b_k1(int, int) AS SELECT v1 FROM t_37603 WHERE b = $1 AND k1 = $2");
      double genericRows = getTopPlanRows(stmt, "EXECUTE by_k1(7)");
      assertEquals(genericRows, getTopPlanRows(stmt, "EXECUTE by_b_k1(" + bucket + ", 7)"), 0);
      // A constant bucket is not expected to match.  The k1 parameter can name a row of any
      // bucket, so the bucket condition is counted.
      stmt.execute("PREPARE by_const_b_k1(int) AS SELECT v1 FROM t_37603 "
          + "WHERE b = " + bucket + " AND k1 = $1");
      assertTrue(getTopPlanRows(stmt, "EXECUTE by_const_b_k1(7)") < genericRows / 2);
      // The same holds for a bucket parameter next to a constant k1.
      stmt.execute("PREPARE by_b_const_k1(int) AS SELECT v1 FROM t_37603 "
          + "WHERE b = $1 AND k1 = 7");
      assertTrue(getTopPlanRows(stmt, "EXECUTE by_b_const_k1(" + bucket + ")")
          < genericRows / 2);
      // A bucket that is written as the function of the k1 parameter is implied.
      stmt.execute("PREPARE by_computed_b_k1(int) AS SELECT v1 FROM t_37603 "
          + "WHERE b = yb_hash_code($1) % 16 AND k1 = $1");
      assertEquals(genericRows, getTopPlanRows(stmt, "EXECUTE by_computed_b_k1(7)"), 0);
      stmt.execute("DEALLOCATE by_k1");
      stmt.execute("DEALLOCATE by_b_k1");
      stmt.execute("DEALLOCATE by_const_b_k1");
      stmt.execute("DEALLOCATE by_b_const_k1");
      stmt.execute("DEALLOCATE by_computed_b_k1");
      stmt.execute("RESET plan_cache_mode");

      // The join on k1 implies a join on the bucket columns of the two tables.  The second
      // table is a copy, because PG removes a join of a table to itself on its key.
      stmt.execute("CREATE TABLE t_37603_copy (k1 INT, k2 INT, v1 INT, "
          + "b INT GENERATED ALWAYS AS (yb_hash_code(k1) % 16) STORED, "
          + "PRIMARY KEY (k1 ASC, k2 ASC)) WITH (colocation = false)");
      stmt.execute("INSERT INTO t_37603_copy (k1, k2, v1) SELECT k1, k2, v1 FROM t_37603");
      stmt.execute("ANALYZE t_37603_copy");
      String join = "SELECT * FROM t_37603 t1 JOIN %s t2 ON t1.k1 = t2.k1 AND t1.k2 = t2.k2";
      String copyJoin = String.format(join, "t_37603_copy");
      assertEquals(getTopPlanRows(stmt, copyJoin),
          getTopPlanRows(stmt, copyJoin + " AND t1.b = t2.b"), 0);
      // yb_hash_code gives an int and a bigint of the same value different results.  The
      // buckets of an int column and of a bigint column do not follow from each other, so the
      // join on them still filters rows.
      String bigJoin = String.format(join, "t_37603_big");
      assertTrue(getTopPlanRows(stmt, bigJoin + " AND t1.b = t2.b")
          < getTopPlanRows(stmt, bigJoin) / 2);

      // A join clause with an OR makes the planner estimate a selectivity early, before it
      // has finished setting up the relation.  The bucket condition must be left out then too.
      String orJoin = "SELECT * FROM t_37603 t, t_37603 u "
          + "WHERE ((t.v1 >= 0 AND t.k2 >= 0) OR (t.v1 < 0 AND u.v1 = 5)) "
          + "AND u.k1 = 5 AND u.k2 = 5 AND t.k1 = 7";
      assertEquals(getTopPlanRows(stmt, orJoin),
          getTopPlanRows(stmt, orJoin + " AND t.b = " + bucket), 0);

      // The bucket index scan has the same estimates in three cases: the planner derives the
      // bucket condition, the query writes it, or both.
      String indexScan =
          "/*+ IndexScan(t_37603 t_37603_b_k1_idx) */ SELECT v1 FROM t_37603 WHERE ";
      stmt.execute("SET yb_enable_derived_equalities = true");
      JsonObject derived = getPlanNode(stmt, indexScan + "k1 = 7", NODE_INDEX_SCAN);
      assertSameSeeksAndNexts(derived,
          getPlanNode(stmt, indexScan + bucketEquality, NODE_INDEX_SCAN));
      assertSameSeeksAndNexts(derived, getPlanNode(stmt, indexScan + bucketList, NODE_INDEX_SCAN));
      stmt.execute("SET yb_enable_derived_equalities = false");
      assertSameSeeksAndNexts(derived,
          getPlanNode(stmt, indexScan + bucketEquality, NODE_INDEX_SCAN));

      // The bucket column follows k1 in this index.  All rows of one k1 value pass the bucket
      // condition, so the scan reads as many rows as it does without that condition.
      String k1Scan = "/*+ IndexScan(t_37603 t_37603_k1_b_idx) */ SELECT v1 FROM t_37603 WHERE ";
      assertSameSeeksAndNexts(getPlanNode(stmt, k1Scan + "k1 = 7", NODE_INDEX_SCAN),
          getPlanNode(stmt, k1Scan + bucketEquality, NODE_INDEX_SCAN));

      // A generated column with a constant expression has the same value in every row.  The
      // planner derives the condition on it.
      stmt.execute("CREATE TABLE t_37603_const (k INT PRIMARY KEY, v INT, "
          + "c INT GENERATED ALWAYS AS (42) STORED) WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_const_idx ON t_37603_const (c ASC, k ASC)");
      stmt.execute("INSERT INTO t_37603_const (k, v) SELECT s, s FROM generate_series(1, 1000) s");
      stmt.execute("ANALYZE t_37603_const");
      stmt.execute("SET yb_enable_derived_equalities = true");
      assertEquals("((c = 42) AND (k = 5))",
          getPlanNode(stmt, "/*+ IndexScan(t_37603_const t_37603_const_idx) */ "
              + "SELECT v FROM t_37603_const WHERE k = 5", NODE_INDEX_SCAN)
              .get("Index Cond").getAsString());

      // With yb_enable_implied_clause_detection off, the bucket condition is counted again.
      stmt.execute("SET yb_enable_implied_clause_detection = false");
      assertTrue(getSeqScanRows(stmt, seqScan + bucketEquality) < equalityRows / 2);
      stmt.execute("RESET yb_enable_implied_clause_detection");

      // The legacy cost model keeps its estimates.
      stmt.execute("SET yb_enable_base_scans_cost_model = false");
      assertTrue(getSeqScanRows(stmt, seqScan + bucketEquality) < equalityRows / 2);
      stmt.execute("SET yb_enable_base_scans_cost_model = true");
    }
  }

  @Test
  public void test37603PinnedDependentKey() throws Exception {
    /*
     * #37603: b and c are computed from k1.  With k1 = 7, the conditions on b and c are implied,
     * and the 100 rows of k1 = 7 all have one value of b and of c.  The seek model divided those
     * rows by the distinct count of the keys before the last one, as if they were spread over
     * all 16 buckets.  A scan that pins b and k1 was then estimated to read 6 or 10 rows.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (k1 INT, k2 INT, v1 INT, "
          + "b INT GENERATED ALWAYS AS (yb_hash_code(k1) % 16) STORED, "
          + "c INT GENERATED ALWAYS AS (k1 * 3) STORED, "
          + "PRIMARY KEY (k1 ASC, k2 ASC)) WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_k1_k2_idx ON t_37603 (k1 ASC, k2 ASC)");
      stmt.execute("CREATE INDEX t_37603_k1_b_c_idx ON t_37603 (k1 ASC, b ASC, c ASC)");
      stmt.execute("CREATE INDEX t_37603_b_k1_idx ON t_37603 (b ASC, k1 ASC)");
      stmt.execute("CREATE INDEX t_37603_b_k1_k2_idx ON t_37603 (b ASC, k1 ASC, k2 ASC)");
      stmt.execute("CREATE INDEX t_37603_expr_k1_idx ON t_37603 "
          + "((yb_hash_code(k1) % 16) ASC, k1 ASC)");
      stmt.execute("CREATE INDEX t_37603_expr_k1_k2_idx ON t_37603 "
          + "((yb_hash_code(k1) % 8) ASC, k1 ASC, k2 ASC)");
      stmt.execute("CREATE INDEX t_37603_text_k1_idx ON t_37603 ((k1::text) ASC, k1 ASC)");
      stmt.execute("INSERT INTO t_37603 (k1, k2, v1) SELECT s % 100, s / 100, s "
          + "FROM generate_series(0, 9999) s");
      stmt.execute("ANALYZE t_37603");
      int bucket = getBucket(stmt, 7);
      // Takes the index to scan and the conditions.
      final String query = "/*+ IndexScan(t_37603 %s) */ SELECT v1 FROM t_37603 WHERE %s";

      // The scan of the plain index reads the 100 rows of k1 = 7.
      JsonObject plain = getPlanNode(stmt,
          String.format(query, "t_37603_k1_k2_idx", "k1 = 7"), NODE_INDEX_SCAN);

      // The dependent keys follow k1.  The planner derives their conditions, or the query
      // writes them.
      for (String conds : new String[] {
          "k1 = 7",
          "k1 = 7 AND b = " + bucket,
          "k1 = 7 AND b = " + bucket + " AND c = 21"}) {
        assertSameSeeksAndNexts(plain, getPlanNode(stmt,
            String.format(query, "t_37603_k1_b_c_idx", conds), NODE_INDEX_SCAN));
      }

      // The dependent key leads the index.  It is a generated column, an operator expression
      // or a cast.
      for (String index : new String[] {
          "t_37603_b_k1_idx", "t_37603_b_k1_k2_idx", "t_37603_expr_k1_idx",
          "t_37603_expr_k1_k2_idx", "t_37603_text_k1_idx"}) {
        assertSameSeeksAndNexts(plain, getPlanNode(stmt,
            String.format(query, index, "k1 = 7"), NODE_INDEX_SCAN));
      }
      assertSameSeeksAndNexts(plain, getPlanNode(stmt,
          String.format(query, "t_37603_b_k1_idx", "b = " + bucket + " AND k1 = 7"),
          NODE_INDEX_SCAN));

      // No condition pins b here.  The scan visits every bucket, and the 500 rows are spread
      // over them.  It reads about as many rows as the scan of the plain index.
      double plainNexts = getPlanNode(stmt,
          String.format(query, "t_37603_k1_k2_idx", "k1 < 5"), NODE_INDEX_SCAN)
          .get("Estimated Nexts").getAsDouble();
      double bucketNexts = getPlanNode(stmt,
          String.format(query, "t_37603_b_k1_k2_idx", "k1 < 5"), NODE_INDEX_SCAN)
          .get("Estimated Nexts").getAsDouble();
      assertTrue("Estimated Nexts: " + bucketNexts,
          bucketNexts >= plainNexts && bucketNexts < plainNexts * 1.25);

      // With yb_enable_implied_clause_detection off, the rows are divided again.
      stmt.execute("SET yb_enable_implied_clause_detection = false");
      assertTrue(
          getPlanNode(stmt, String.format(query, "t_37603_b_k1_idx", "k1 = 7"), NODE_INDEX_SCAN)
              .get("Estimated Nexts").getAsDouble()
          < plain.get("Estimated Nexts").getAsDouble() * 0.75);
      stmt.execute("RESET yb_enable_implied_clause_detection");
    }
  }

  @Test
  public void test37603JoinClausesOfOneEquivalenceClass() throws Exception {
    /*
     * #37603: the detection leaves out only a condition on a computed expression.  Here no
     * column is computed.  PG generates x = z and y = z for the index scan from one equivalence
     * class.  The two conditions are on different key columns and both filter rows, so the
     * plan costs the same with the detection on and off.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE TABLE t_37603 (id INT PRIMARY KEY, x INT, y INT, v INT) "
          + "WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_x_y_idx ON t_37603 (x ASC, y ASC)");
      stmt.execute("INSERT INTO t_37603 SELECT s, s % 100, s % 100, s "
          + "FROM generate_series(0, 9999) s");
      stmt.execute("CREATE TABLE t_37603_outer (z INT PRIMARY KEY, w INT) "
          + "WITH (colocation = false)");
      stmt.execute("INSERT INTO t_37603_outer SELECT s, s FROM generate_series(0, 99) s");
      stmt.execute("ANALYZE t_37603, t_37603_outer");
      String query = "/*+ Leading((t_37603_outer t_37603)) NestLoop(t_37603_outer t_37603) "
          + "IndexScan(t_37603 t_37603_x_y_idx) Set(yb_bnl_batch_size 1) */ "
          + "SELECT * FROM t_37603 JOIN t_37603_outer "
          + "ON t_37603.x = t_37603_outer.z AND t_37603.y = t_37603_outer.z "
          + "WHERE t_37603_outer.w < 10";
      assertEquals("((x = t_37603_outer.z) AND (y = t_37603_outer.z))",
          getPlanNode(stmt, query, NODE_INDEX_SCAN).get("Index Cond").getAsString());
      Cost cost = getExplainTotalCost(stmt, query);
      stmt.execute("SET yb_enable_implied_clause_detection = false");
      assertEquals(0, cost.compareTo(getExplainTotalCost(stmt, query)));
      stmt.execute("RESET yb_enable_implied_clause_detection");
    }
  }

  @Test
  public void test37603CancelDuringPlanTimeEvaluation() throws Exception {
    /*
     * #37603: the planner evaluates the expression of a generated column at plan time, and it
     * ignores an error of the expression.  A statement timeout that fires during the
     * evaluation is not such an error.  It must cancel the statement.
     */
    try (Statement stmt = this.connection2.createStatement()) {
      stmt.execute("CREATE FUNCTION slow_bucket_37603(int) RETURNS int IMMUTABLE "
          + "LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_sleep(0.5); RETURN $1 % 16; END $$");
      stmt.execute("CREATE TABLE t_37603 (k1 INT PRIMARY KEY, v1 INT, "
          + "b INT GENERATED ALWAYS AS (slow_bucket_37603(k1)) STORED) "
          + "WITH (colocation = false)");
      stmt.execute("CREATE INDEX t_37603_b_k1_idx ON t_37603 (b ASC, k1 ASC)");
      stmt.execute("SET statement_timeout = 100");
      runInvalidQuery(stmt, "EXPLAIN SELECT v1 FROM t_37603 WHERE b = 7 AND k1 = 7",
          "canceling statement due to statement timeout");
      stmt.execute("RESET statement_timeout");
    }
  }
}
