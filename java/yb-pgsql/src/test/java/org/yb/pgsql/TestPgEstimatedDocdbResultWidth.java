package org.yb.pgsql;

import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_AGGREGATE;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_APPEND;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_INDEX_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_INDEX_ONLY_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_MODIFY_TABLE;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_RESULT;
import static org.yb.pgsql.ExplainAnalyzeUtils.NODE_SEQ_SCAN;
import static org.yb.pgsql.ExplainAnalyzeUtils.getExplainOutput;
import static org.yb.pgsql.ExplainAnalyzeUtils.testExplainDebug;
import static org.yb.AssertionWrappers.assertEquals;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLWarning;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.ExplainAnalyzeUtils.PlanCheckerBuilder;
import org.yb.pgsql.ExplainAnalyzeUtils.TopLevelCheckerBuilder;
import org.yb.util.json.Checkers;
import org.yb.util.json.JsonUtil;

import com.google.gson.JsonObject;
import com.google.gson.JsonParser;

@RunWith(value=YBTestRunner.class)
public class TestPgEstimatedDocdbResultWidth extends BasePgSQLTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgEstimatedDocdbResultWidth.class);

  private static TopLevelCheckerBuilder makeTopLevelBuilder() {
    return JsonUtil.makeCheckerBuilder(TopLevelCheckerBuilder.class, false);
  }

  private static PlanCheckerBuilder makePlanBuilder() {
    return JsonUtil.makeCheckerBuilder(PlanCheckerBuilder.class, false);
  }

  private void testDocdbResultWidhEstimationHelperAppendPlans(
      Statement stmt, String query, String table_name,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_APPEND)
                      .plans(makePlanBuilder()
                      .relationName(table_name)
                      .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                      .build(),
                      makePlanBuilder()
                      .nodeType(NODE_RESULT)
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

  private void testDocdbResultWidhEstimationHelperModifyTable(
      Statement stmt, String query, String table_name,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_MODIFY_TABLE)
                  .plans(makePlanBuilder()
                      .relationName(table_name)
                      .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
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

  private void testDocdbResultWidhEstimationHelper(
      Statement stmt, String query, String table_name,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .relationName(table_name)
                  .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
                  .build())
              .build());
    }
    catch (AssertionError e) {
      LOG.info("Failed Query: " + query);
      LOG.info(e.toString());
      throw e;
    }
  }

  private void testAggregateFunctionsDocdbResultWidhEstimationHelper(
      Statement stmt, String query,
      String table_name,
      Integer expected_docdb_result_width) throws Exception {
    try {
      testExplainDebug(stmt, query,
          makeTopLevelBuilder()
              .plan(makePlanBuilder()
                  .nodeType(NODE_AGGREGATE)
                  .plans(makePlanBuilder()
                    .nodeType(NODE_SEQ_SCAN)
                    .relationName(table_name)
                    .estimatedDocdbResultWidth(Checkers.equal(expected_docdb_result_width))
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

  private static JsonObject getExplainDebugPlan(Statement stmt, String query) throws Exception {
    String json = getExplainOutput(stmt, query, "json", true /* analyze */, true /* costs */,
                                   true /* debug */, true /* dist */, false /* summary */,
                                   false /* timing */, false /* verbose */);
    return JsonParser.parseString(json).getAsJsonArray().get(0).getAsJsonObject()
        .getAsJsonObject("Plan");
  }

  /* A scan hint prunes the planner's index list before the hinted scan is costed, which must not
   * change the scan's estimated width.  Compare the hinted scan, planned with hinted_scan_guc off
   * so that only the hint can pick it, with the same scan picked by turning other_scan_gucs off
   * instead, and with a hint naming no existing index, which pg_hint_plan ignores.
   */
  private void testHintedDocdbResultWidthHelper(
      Statement stmt, String table_name, String hint, String hinted_scan_guc, String query,
      String... other_scan_gucs) throws Exception {
    for (String guc : other_scan_gucs) {
      stmt.execute(String.format("SET %s = off", guc));
    }
    JsonObject unhinted = getExplainDebugPlan(stmt, query);
    JsonObject bad_hinted = getExplainDebugPlan(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_no_such_index) */ %2$s", table_name, query));
    for (String guc : other_scan_gucs) {
      stmt.execute(String.format("RESET %s", guc));
    }

    stmt.execute(String.format("SET %s = off", hinted_scan_guc));
    JsonObject hinted = getExplainDebugPlan(stmt, hint + " " + query);
    stmt.execute(String.format("RESET %s", hinted_scan_guc));

    for (String key : new String[] {"Node Type", "Index Name", "Estimated Docdb Result Width"}) {
      assertEquals(String.format("%s of %s %s", key, hint, query),
                   unhinted.get(key), hinted.get(key));
      assertEquals(String.format("%s of %s with a hint naming no index", key, query),
                   unhinted.get(key), bad_hinted.get(key));
    }
  }

  private void helperTestsForFixedTypeSizes(Statement stmt, String table_name,
                                                        String type_name, Integer type_size,
                                                        String value) throws Exception {
    /* The result contains 1 byte for null_indicator for each value. */
    Integer value_size = type_size + 1;
    /* The ybctid for keys with fixed size consists of 1 byte for null indicator, followed by 8
     * bytes for size and 1 byte for group termination. Additionally, each key value is prefixed by
     * 1 byte value type indicator.
     */
    Integer ybctid_size = 10 + 2 * (type_size + 1);

    stmt.execute(String.format("CREATE TABLE %1$s (k1 %2$s, k2 %2$s, v1 %2$s, v2 %2$s, " +
                               "PRIMARY KEY (k1 ASC, k2 ASC))", table_name, type_name));
    stmt.execute(String.format("CREATE INDEX %1$s_index ON %1$s (v1 ASC, v2 ASC)",
                               table_name, type_name));
    stmt.execute(String.format("INSERT INTO %1$s values(%2$s, %2$s, %2$s, %2$s)",
                               table_name, value));
    stmt.execute(String.format("ANALYZE %1$s", table_name));
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1 FROM %1$s", table_name),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT v1 FROM %1$s", table_name),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, k2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, v1 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT v1, v2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, k2, v1, v2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 4 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT * FROM %1$s", table_name),
        String.format("%1$s", table_name), 4 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT 0 FROM %1$s", table_name),
        String.format("%1$s", table_name), ybctid_size);

    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s",
            table_name, value),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s "
            + "and k2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s "
            + "and k2 > %2$s and v1 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s "
            + "and k2 > %2$s and v1 > %2$s and v2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);

    /* In case of Index Only Scan when no column is projected and no index conditions are present,
     * then the ybctid is returned. If no columns are projected, but index condition exists, then
     * the columns used in the index condition are returned.
     */
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s ",
                      table_name, value),
        String.format("%1$s", table_name), 2 * ybctid_size - 2);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s " +
                      "WHERE v1 > %2$s", table_name, value),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s " +
                      "WHERE v1 > %2$s and v2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);

    testHintedDocdbResultWidthHelper(stmt, table_name,
        String.format("/*+ SeqScan(%1$s) */", table_name), "enable_seqscan",
        String.format("SELECT 0 FROM %1$s WHERE k1 > %2$s", table_name, value),
        "enable_indexscan", "enable_indexonlyscan");

    /* Only a hint picks this scan (with seq scans off, SELECT 0 scans the primary key index
     * instead), so it has no unhinted counterpart to compare with.  With index only scans off, the
     * planner first costs the index after the hint has pruned the primary key index.
     */
    stmt.execute("SET enable_indexonlyscan = off");
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * ybctid_size - 2);
    stmt.execute("RESET enable_indexonlyscan");
  }

  private void helperTestsForStringTypes(Statement stmt, String table_name,
                                         String type_name, Integer type_size,
                                         String value) throws Exception {
    /* The result contains 1 byte for null indicator, 8 bytes for the size, and 1 byte for null
     * termination for each value. */
    Integer value_size = 10 + type_size;

    /* The size of the ybctid is computed as follows. The ybctid consists of 1 byte for null
     * indicator, 8 bytes for size and 1 byte for group termination. Additionally, each key value
     * is prefixed by 1 Byte value type indicator, and has 2 bytes for double null termination.
     */
    Integer ybctid_size = 10 + 2 * (type_size + 3);

    stmt.execute(String.format("CREATE TABLE %1$s (k1 %2$s, k2 %2$s, v1 %2$s, v2 %2$s, " +
                               "PRIMARY KEY (k1 ASC, k2 ASC))", table_name, type_name));
    stmt.execute(String.format("CREATE INDEX %1$s_index ON %1$s (v1 ASC, v2 ASC)",
                               table_name, type_name));
    stmt.execute(String.format("INSERT INTO %1$s values(%2$s, %2$s, %2$s, %2$s)",
                               table_name, value));
    stmt.execute(String.format("ANALYZE %1$s", table_name));
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1 FROM %1$s", table_name),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT v1 FROM %1$s", table_name),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, k2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, v1 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT v1, v2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT k1, k2, v1, v2 FROM %1$s", table_name),
        String.format("%1$s", table_name), 4 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT * FROM %1$s", table_name),
        String.format("%1$s", table_name), 4 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("SELECT 0 FROM %1$s", table_name),
        String.format("%1$s", table_name), ybctid_size);
    /* In some cases, the following queries result in seq scans, while in others they result in
     * index scans. In each case the expected size of the output is different. To test both, we
     * force both plans.
     */
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ SeqScan(%1$s) */ SELECT 0 FROM %1$s WHERE k1 > %2$s",
                      table_name, value),
        String.format("%1$s", table_name), ybctid_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ SeqScan(%1$s) */ SELECT 0 FROM %1$s WHERE k1 > %2$s " +
                      "and k2 > %2$s", table_name, value),
        String.format("%1$s", table_name), ybctid_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ SeqScan(%1$s) */ SELECT 0 FROM %1$s WHERE k1 > %2$s " +
                      "and k2 > %2$s and v1 > %2$s", table_name, value),
        String.format("%1$s", table_name), ybctid_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ SeqScan(%1$s) */ SELECT 0 FROM %1$s WHERE k1 > %2$s and " +
                      "k2 > %2$s and v1 > %2$s and v2 > %2$s", table_name, value),
        String.format("%1$s", table_name), ybctid_size);

    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s",
                      table_name, value),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s " +
                      "and k2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s " +
                      "and k2 > %2$s and v1 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexScan(%1$s %1$s_pkey) */ SELECT 0 FROM %1$s WHERE k1 > %2$s " +
                      "and k2 > %2$s and v1 > %2$s and v2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);

    /* In case of Index Only Scan when no column is projected and no index conditions are present,
     * then the ybctid is returned. If no columns are projected, but index condition exists, then
     * the columns used in the index condition are returned.
     */
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s ",
                      table_name, value),
        String.format("%1$s", table_name), 2 * ybctid_size - 2);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s " +
                      "WHERE v1 > %2$s", table_name, value),
        String.format("%1$s", table_name), value_size);
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s " +
                      "WHERE v1 > %2$s and v2 > %2$s", table_name, value),
        String.format("%1$s", table_name), 2 * value_size);

    testHintedDocdbResultWidthHelper(stmt, table_name,
        String.format("/*+ SeqScan(%1$s) */", table_name), "enable_seqscan",
        String.format("SELECT 0 FROM %1$s WHERE k1 > %2$s", table_name, value),
        "enable_indexscan", "enable_indexonlyscan");

    /* Only a hint picks this scan (with seq scans off, SELECT 0 scans the primary key index
     * instead), so it has no unhinted counterpart to compare with.  With index only scans off, the
     * planner first costs the index after the hint has pruned the primary key index.
     */
    stmt.execute("SET enable_indexonlyscan = off");
    testDocdbResultWidhEstimationHelper(stmt,
        String.format("/*+ IndexOnlyScan(%1$s %1$s_index) */ SELECT 0 FROM %1$s", table_name),
        String.format("%1$s", table_name), 2 * ybctid_size - 2);
    stmt.execute("RESET enable_indexonlyscan");
  }

  @Before
  public void setUp() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET yb_enable_optimizer_statistics = true");
      stmt.execute("SET yb_enable_base_scans_cost_model = true");
      stmt.execute("SET yb_bnl_batch_size = 1024");
    }
  }

  @Test
  public void testDocdbResultWidthEstimationFixedSizeTypes() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      helperTestsForFixedTypeSizes(stmt, "t_int", "int", 4, "1");
      helperTestsForFixedTypeSizes(stmt, "t_double", "double precision", 8, "1.1");
      helperTestsForFixedTypeSizes(stmt, "t_timestamp", "timestamp", 8, "'2024-01-01 01:01:01-01'");
    }
  }

  @Test
  public void testDocdbResultWidthEstimationStringTypes() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      helperTestsForStringTypes(stmt, "t_char_4", "char(4)", 4, "'abcd'");
      helperTestsForStringTypes(stmt, "t_char_16", "char(16)", 16,
                                         "'abcdefghijklmnop'");
      helperTestsForStringTypes(stmt, "t_char_64", "char(64)", 64,
          "'abcdefghijklmnopabcdefghijklmnopabcdefghijklmnopabcdefghijklmnop'");

      helperTestsForStringTypes(stmt, "t_varchar_4", "varchar(4)", 4, "'abcd'");
      helperTestsForStringTypes(stmt, "t_varchar_16", "varchar(16)", 16,
                                     "'abcdefghijklmnop'");
      helperTestsForStringTypes(stmt, "t_varchar_64", "varchar(64)", 64,
        "'abcdefghijklmnopabcdefghijklmnopabcdefghijklmnopabcdefghijklmnop'");

      helperTestsForStringTypes(stmt, "t_numeric_8_4", "numeric(8, 4)",
                                6, "1234.1234");
      helperTestsForStringTypes(stmt, "t_numeric_16_8", "numeric(16, 8)",
                                10, "12345678.12345678");
    }
  }

  @Test
  public void testDocdbResultWidthEstimationCompositeIndices() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_int_hash_range_key (h1 INT, h2 INT, r1 INT, r2 INT, " +
                   "v1 INT, v2 INT, PRIMARY KEY ((h1, h2) HASH, r1 ASC, r2 ASC))");
      stmt.execute("INSERT INTO t_int_hash_range_key values (1, 1, 1, 1, 1, 1)");
      stmt.execute("ANALYZE t_int_hash_range_key");
      testDocdbResultWidhEstimationHelper(stmt, "SELECT h1 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 5);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT r1 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 5);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT h1, r1 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 10);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT h1, r1, v1 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 15);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT v1 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 5);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT v1, v2 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 10);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT * FROM t_int_hash_range_key",
          "t_int_hash_range_key", 30);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT h1, h2, r1, r2, v1, v2 FROM " +
          "t_int_hash_range_key", "t_int_hash_range_key", 30);
      testDocdbResultWidhEstimationHelper(stmt, "SELECT 0 FROM t_int_hash_range_key",
          "t_int_hash_range_key", 34);

      stmt.execute("CREATE TABLE t_int_numeric_hash_range_key (hi1 INT, hn2 NUMERIC(16, 8), " +
          "ri1 INT, rn2 NUMERIC(16, 8), vi1 INT, vn2 NUMERIC(16, 8), " +
          "PRIMARY KEY ((hi1, hn2) HASH, ri1 ASC, rn2 ASC))");
      stmt.execute("INSERT INTO t_int_numeric_hash_range_key values (1, 1, 1, 1, 1, 1)");
      stmt.execute("ANALYZE t_int_numeric_hash_range_key");
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hi1 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 5);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT ri1 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 5);
      /* Actual result width is 17. PG over-estimates size of numeric  */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hi1, hn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 19);
      /* Actual result width is 17. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT ri1, rn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 19);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hi1, ri1 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 10);
      /* Actual result width is 24. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hn2, rn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 28);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hi1, ri1, vi1 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 15);
      /* Actual result width is 36. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hn2, rn2, vn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 42);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT vi1 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 5);
      /* Actual result width is 17. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT vi1, vn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 19);
      /* Actual result width is 51. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 57);
      /* Actual result width is 51. PG over-estimates size of numeric */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hi1, hn2, ri1, rn2, vi1, vn2 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 57);
      /* Actual width is 30, but PG overestimates the size of numeric.  */
      testDocdbResultWidhEstimationHelper(stmt, "SELECT 0 FROM t_int_numeric_hash_range_key",
          "t_int_numeric_hash_range_key", 38);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationArraysAndUserDefinedTypes() throws Exception {
    /* TODO(#20955) : Some aggregate functions can be pushed down to DocDB,
     * but it is not modeled properly in the cost model.
     */
    try (Statement stmt = connection.createStatement()) {

      stmt.execute("CREATE TYPE two_ints AS (i1 INTEGER, i2 INTEGER)");
      stmt.execute("CREATE TABLE test_ints (v two_ints)");
      stmt.execute("INSERT INTO test_ints values (ROW(1, 1))");
      stmt.execute("ANALYZE test_ints");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_ints", "test_ints", 38);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT (v).i1 FROM test_ints", "test_ints", 38);

      stmt.execute("CREATE TABLE test_int_array (v int[4])");
      stmt.execute("INSERT INTO test_int_array values ('{1, 2, 3, 4}')");
      stmt.execute("ANALYZE test_int_array");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_int_array", "test_int_array", 46);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT v[1] FROM test_int_array", "test_int_array", 46);

      stmt.execute("CREATE TYPE two_numerics AS (n1 NUMERIC(8, 4), n2 NUMERIC(8, 4))");
      stmt.execute("CREATE TABLE test_numerics (v two_numerics)");
      stmt.execute("INSERT INTO test_numerics values (ROW(1234.1234, 1234.1234))");
      stmt.execute("ANALYZE test_numerics");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_numerics", "test_numerics", 44);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT (v).n1 FROM test_numerics", "test_numerics", 44);

      stmt.execute("CREATE TABLE test_numeric_array (v numeric(8, 4)[4])");
      stmt.execute("INSERT INTO test_numeric_array values " +
          "('{1234.1234, 2345.2345, 3456.3456, 4567.4567}')");
      stmt.execute("ANALYZE test_numeric_array");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_numeric_array", "test_numeric_array", 78);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT v[1] FROM test_numeric_array", "test_numeric_array", 78);

      stmt.execute("CREATE TYPE two_varchars AS (v1 VARCHAR(8), v2 VARCHAR(8))");
      stmt.execute("CREATE TABLE test_varchars (v two_varchars)");
      stmt.execute("INSERT INTO test_varchars values (ROW('abcdefgh', 'abcdefgh'))");
      stmt.execute("ANALYZE test_varchars");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_varchars", "test_varchars", 48);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT (v).v1 FROM test_varchars", "test_varchars", 48);

      stmt.execute("CREATE TABLE test_varchar_array (v varchar(4)[4])");
      stmt.execute("INSERT INTO test_varchar_array values " +
          "('{\"abcd\", \"abcd\", \"abcd\", \"abcd\"}')");
      stmt.execute("ANALYZE test_varchar_array");

      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT * FROM test_varchar_array", "test_varchar_array", 62);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT v[1] FROM test_varchar_array", "test_varchar_array", 62);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationAggregateFunctions() throws Exception {
    /* TODO(#20955) : Some aggregate functions can be pushed down to DocDB,
     * but it is not modeled properly in the cost model.
     */
    try (Statement stmt = connection.createStatement()) {

      stmt.execute("CREATE TABLE t_20955 (i1 INT, i2 INT, i3 INT)");
      stmt.execute("INSERT INTO t_20955 values (1, 1, 1)");
      stmt.execute("ANALYZE t_20955");

      /* Actual result 9 (1 byte for null indicator and 8 byte for int64 result */
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT count(i1) FROM t_20955", "t_20955", 5);
      /* Actual result 9 (1 byte for null indicator and 8 byte for int64 result */
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT sum(i1) FROM t_20955", "t_20955", 5);
      /* Actual result 18 (1 byte for null indicator and 17 byte for numeric result */
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT sum(i1) FROM t_20955", "t_20955", 5);

      /* Result min and max have same type as input columns */
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT min(i1) FROM t_20955", "t_20955", 5);
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT max(i1) FROM t_20955", "t_20955", 5);

      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
          "SELECT count(*) FROM t_20955", "t_20955", 9);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationRecheckColumns() throws Exception {
    /* An index scan requests the columns of its index conditions, to recheck the conditions, so
     * DocDB returns them along with the columns of the select list (#20956).
     */
    try (Statement stmt = connection.createStatement()) {

      stmt.execute("CREATE TABLE t_20956 (i1 INT, i2 INT, PRIMARY KEY (i1 ASC))");
      stmt.execute("CREATE INDEX t_20956_i2_idx ON t_20956 (i2 ASC) INCLUDE (i1)");
      stmt.execute("INSERT INTO t_20956 values (1, 1)");
      stmt.execute("ANALYZE t_20956");

      /* Both conditions on i1 are index conditions. DocDB returns i1 for them and i2 for the
       * select list.
       */
      testDocdbResultWidhEstimationHelper(stmt, "/*+IndexScan(t_20956)*/ SELECT i2 FROM t_20956 " +
          "WHERE i1 = 1 and i1 in (2, 3, 4)",
          "t_20956", 10);

      /* The same through a secondary index: i2 for the index condition, i1 for the select list. */
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+IndexScan(t_20956 t_20956_i2_idx)*/ SELECT i1 FROM t_20956 WHERE i2 >= 1",
          "t_20956", 10);
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+IndexOnlyScan(t_20956 t_20956_i2_idx)*/ SELECT i1 FROM t_20956 WHERE i2 >= 1",
          "t_20956", 10);

      /* A condition on one column of a two-column hash key is an index condition that DocDB does
       * not enforce. DocDB returns the column of the condition all the same.
       */
      stmt.execute("CREATE TABLE t_20956_hash (h1 INT, h2 INT, v INT, " +
          "PRIMARY KEY ((h1, h2) HASH))");
      stmt.execute("CREATE INDEX t_20956_hash_v_idx ON t_20956_hash ((v, h2) HASH) INCLUDE (h1)");
      stmt.execute("INSERT INTO t_20956_hash values (1, 1, 1)");
      stmt.execute("ANALYZE t_20956_hash");
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+IndexScan(t_20956_hash t_20956_hash_pkey)*/ SELECT v FROM t_20956_hash WHERE h1 = 1",
          "t_20956_hash", 10);
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+IndexScan(t_20956_hash t_20956_hash_pkey)*/ SELECT 0 FROM t_20956_hash WHERE h1 = 1",
          "t_20956_hash", 5);
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+IndexOnlyScan(t_20956_hash t_20956_hash_v_idx)*/ SELECT h1 FROM t_20956_hash " +
          "WHERE v = 1",
          "t_20956_hash", 10);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationLongStrings() throws Exception {
    /* The statistics count a 4-byte length header for a value longer than 126 bytes, where a
     * shorter value has a 1-byte header. DocDB sends neither: the result holds 1 byte for the
     * null indicator, 8 bytes for the size and 1 byte for null termination, as for the shorter
     * strings above.
     */
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_long_strings (k INT, c CHAR(200), v VARCHAR(200), " +
                   "PRIMARY KEY (k ASC))");
      stmt.execute("INSERT INTO t_long_strings VALUES (1, repeat('a', 200), repeat('b', 200))");
      stmt.execute("ANALYZE t_long_strings");
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT c FROM t_long_strings", "t_long_strings", 210);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT v FROM t_long_strings", "t_long_strings", 210);
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT c, v FROM t_long_strings", "t_long_strings", 420);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationPaddedChars() throws Exception {
    /* A CHAR(n) value is stored and sent without its padding, while the statistics measure the
     * padded value. The estimate takes the length without the padding from the column's most
     * common values and histogram bounds. The result holds 1 byte for the null indicator, 8 bytes
     * for the size, the value without its padding and 1 byte for null termination.
     */
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_padded_chars (k INT, mcv CHAR(10), hist CHAR(10), " +
                   "mixed CHAR(10), wide CHAR(200), over_limit CHAR(1100), " +
                   "PRIMARY KEY (k ASC))");
      stmt.execute("INSERT INTO t_padded_chars SELECT i, 'abc', lpad(i::text, 5, '0'), " +
                   "CASE WHEN i % 2 = 0 THEN 'ab' ELSE lpad(i::text, 6, '0') END, " +
                   "lpad(i::text, 150, '0'), 'abc' FROM generate_series(1, 1000) i");
      stmt.execute("ANALYZE t_padded_chars");
      /* One most common value of 3 characters. */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT mcv FROM t_padded_chars", "t_padded_chars", 13);
      /* Histogram bounds of 5 characters each. */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT hist FROM t_padded_chars", "t_padded_chars", 15);
      /* A most common value of 2 characters in half of the rows, and histogram bounds of 6
       * characters each for the other half.
       */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT mixed FROM t_padded_chars", "t_padded_chars", 14);
      /* Values of 150 characters in a CHAR(200). */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT wide FROM t_padded_chars", "t_padded_chars", 160);
      /* ANALYZE measures the padded value and keeps no value wider than 1024 bytes. A
       * CHAR(1100) column therefore has no most common values and no histogram bounds, and the
       * estimate counts the padding of its 3-character values.
       */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT over_limit FROM t_padded_chars", "t_padded_chars", 1110);

      /* A single row leaves the column without most common values and histogram bounds, and
       * the estimate counts the padding.
       */
      stmt.execute("CREATE TABLE t_padded_chars_one_row (k INT, c CHAR(10), " +
                   "PRIMARY KEY (k ASC))");
      stmt.execute("INSERT INTO t_padded_chars_one_row VALUES (1, 'abc')");
      stmt.execute("ANALYZE t_padded_chars_one_row");
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT c FROM t_padded_chars_one_row", "t_padded_chars_one_row", 20);
    }
  }

  /**
   * A whole-row reference fetches every column that is not dropped. Every UPDATE carries one to
   * rebuild its unchanged columns, and so does a DELETE on a table with a secondary index.
   */
  @Test
  public void testDocdbResultWidthEstimationWholeRow() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_whole_row (k1 INT, k2 INT, v1 INT, v2 INT, " +
                   "PRIMARY KEY (k1 ASC, k2 ASC))");
      stmt.execute("CREATE INDEX t_whole_row_v1 ON t_whole_row (v1 ASC)");
      stmt.execute("INSERT INTO t_whole_row VALUES (1, 1, 1, 1)");
      stmt.execute("ANALYZE t_whole_row");

      /* Each int column is 4 bytes plus 1 byte for the null indicator. */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT t FROM t_whole_row t", "t_whole_row", 20);
      /* Columns referenced next to the whole row are not counted twice. */
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT t, k1, v1 FROM t_whole_row t", "t_whole_row", 20);

      /* The ybctid is returned as well: 1 byte for the null indicator, 8 bytes for the size, 5
       * bytes for each of the 2 key columns, and 1 byte for group termination.
       */
      testDocdbResultWidhEstimationHelperModifyTable(stmt,
          "/*+ SeqScan(t_whole_row) */ UPDATE t_whole_row SET v1 = k1", "t_whole_row", 40);
      testDocdbResultWidhEstimationHelperModifyTable(stmt,
          "/*+ SeqScan(t_whole_row) */ DELETE FROM t_whole_row WHERE v2 < 0", "t_whole_row", 40);

      /* A dropped column is not fetched. */
      stmt.execute("ALTER TABLE t_whole_row DROP COLUMN v2");
      testDocdbResultWidhEstimationHelper(stmt,
          "SELECT t FROM t_whole_row t", "t_whole_row", 15);
      testDocdbResultWidhEstimationHelperModifyTable(stmt,
          "/*+ SeqScan(t_whole_row) */ UPDATE t_whole_row SET v1 = k1", "t_whole_row", 35);
    }
  }

  /**
   * An Index Only Scan fetches ybidxbasectid in place of the primary key columns that it decodes
   * from it, and a scan fetches the ybctid for tableoid, which is not stored.
   */
  @Test
  public void testDocdbResultWidthEstimationDecodedPkAndTableoid() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_decoded_pk (k INT, a INT, b INT, PRIMARY KEY (k ASC))");
      stmt.execute("CREATE INDEX t_decoded_pk_a ON t_decoded_pk (a ASC)");
      stmt.execute("INSERT INTO t_decoded_pk SELECT i, i, i FROM generate_series(1, 10) i");
      stmt.execute("ANALYZE t_decoded_pk");
      stmt.execute("SET yb_enable_primary_key_decode_from_index = on");

      /* The column a is 5 bytes. The ybidxbasectid is 1 byte for the null indicator, 8 bytes for
       * the size, 5 bytes for the key column, and 1 byte for group termination.
       */
      testDocdbResultWidhEstimationHelper(stmt,
          "/*+ IndexOnlyScan(t_decoded_pk t_decoded_pk_a) */ SELECT k FROM t_decoded_pk " +
          "WHERE a >= 0", "t_decoded_pk", 20);

      testDocdbResultWidhEstimationHelper(stmt,
          "/*+ SeqScan(t_decoded_pk) */ SELECT tableoid FROM t_decoded_pk", "t_decoded_pk", 15);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationSystemTablesYbctid() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      /*
       * When no columns are projected from the table, DocDB returns ybctid of
       * each row. In case a sequantial scan or scan of primary index, it
       * returns ybctid of the base table. In case of secondary index only scan,
       * it returns the ybctid of the index.
       */
      testDocdbResultWidhEstimationHelper(stmt, "SELECT 0 FROM pg_class",
        "pg_class", 15);
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(pg_class pg_class_relname_nsp_index) */ SELECT 0 FROM pg_class",
        "pg_class", 93);
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(pg_class pg_class_tblspc_relfilenode_index) */ SELECT 0 FROM pg_class",
        "pg_class", 33);

      /*
       * #21828: Result width was estimated to be 0 in queries where no column
       *         is projected.
       * Apart from the queries covered above, no column is projected in the
       * following queries either and DocDB returns ybctid. This was missed
       * earlier due to the corner case with UNION ALL.
       */
      testDocdbResultWidhEstimationHelperAppendPlans(stmt, "SELECT 0 FROM pg_class" +
        " UNION ALL SELECT 0",
        "pg_class", 15);
      testDocdbResultWidhEstimationHelperAppendPlans(stmt,
        "/*+ IndexOnlyScan(pg_class pg_class_relname_nsp_index) */ SELECT 0 FROM pg_class" +
        " UNION ALL SELECT 0",
        "pg_class", 93);
      testDocdbResultWidhEstimationHelperAppendPlans(stmt,
        "/*+ IndexOnlyScan(pg_class pg_class_tblspc_relfilenode_index) */ SELECT 0 FROM pg_class" +
        " UNION ALL SELECT 0",
        "pg_class", 33);

      /*
       * count(*) is pushed down to DocDB and DocDB returns the result of type
       * INT which is 8 bytes and 1 byte for null indicator.
       */
      testAggregateFunctionsDocdbResultWidhEstimationHelper(stmt,
        "/*+ SeqScan(pg_class) */ SELECT count(*) FROM pg_class",
        "pg_class", 9);
    }
  }

  @Test
  public void testDocdbResultWidthEstimationExpressionIndexYbctid() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE test_table (v1 int, v2 int, v3 varchar(16), v4 varchar(32))");
      stmt.execute("CREATE INDEX test_index_1 ON test_table (v1, (v1 + v2), v2, " +
        "sqrt(v2), v3, (v3 || v4), v4)");
      stmt.execute(
        "CREATE INDEX test_index_2 ON test_table ((v1 + v2), sqrt(v2), (v3 || v4))");
      stmt.execute(
        "CREATE INDEX test_index_3 ON test_table ((v1::text || v2::text), " +
        "(sqrt(v2)::text || v3 || v4))");
      stmt.execute("INSERT INTO test_table (SELECT s, s, left(md5(random()::text), 16), " +
        "md5(random()::text) FROM generate_series(1, 10000) s)");
      stmt.execute("ANALYZE test_table");

      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ SeqScan(test_table) */ SELECT 0 FROM test_table",
        "test_table", 33);
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(test_table test_index_1) */ SELECT 0 FROM test_table",
        "test_table", 177);
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(test_table test_index_2) */ SELECT 0 FROM test_table",
        "test_table", 113);
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(test_table test_index_3) */ SELECT 0 FROM test_table",
        "test_table", 128);

      stmt.execute("CREATE INDEX test_index_4 ON test_table " +
        "((sqrt(v1)::text || v3), (sqrt(v2)::text || v4))");

      // Without running ANALYZE, the result width is incorrect for test_index_4
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(test_table test_index_4) */ SELECT 0 FROM test_table",
        "test_table", 49);

      stmt.execute("ANALYZE test_table");

      // After running ANALYZE, result width is updated for test_index_4
      testDocdbResultWidhEstimationHelper(stmt,
        "/*+ IndexOnlyScan(test_table test_index_4) */ SELECT 0 FROM test_table",
        "test_table", 137);
    }
  }

  /**
   * Test that there aren't any warnings generated for valid queries (#24819).
   */
  @Test
  public void testNoRelcacheReferenceLeakWithExpressionIndex() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET yb_enable_base_scans_cost_model = on");
      stmt.execute("CREATE TABLE t (a int, b int)");
      stmt.execute("CREATE INDEX ON t ((a % 10) asc)");

      // Capture warnings for select query
      List<SQLWarning> selectWarnings = new ArrayList<>();
      ResultSet rs = stmt.executeQuery("SELECT * FROM t WHERE a % 10 = 0");
      SQLWarning warning = stmt.getWarnings();
      while (warning != null) {
        selectWarnings.add(warning);
        warning = warning.getNextWarning();
      }
      rs.close();

      // Capture warnings for explain query
      List<SQLWarning> explainWarnings = new ArrayList<>();
      rs = stmt.executeQuery("EXPLAIN SELECT * FROM t WHERE a % 10 = 0");
      warning = stmt.getWarnings();
      while (warning != null) {
        explainWarnings.add(warning);
        warning = warning.getNextWarning();
      }
      rs.close();

      assertEquals("No warnings should be generated for SELECT query", 0, selectWarnings.size());
      assertEquals("No warnings should be generated for EXPLAIN query", 0, explainWarnings.size());
    }
  }
}
