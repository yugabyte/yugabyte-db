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

import java.sql.Statement;
import java.util.Arrays;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Checks that GROUP BY pushdown stays off while the AutoFlag
 * ysql_yb_enable_docdb_groupby_pushdown_infra is off, as it is during an upgrade from a version
 * whose tservers don't understand a grouped aggregate request. Those tservers would treat the
 * request as a plain aggregate and return wrong results without an error.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgGroupByPushdownInfraOff extends BasePgSQLTest {
  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_yb_enable_docdb_groupby_pushdown_infra", "false");
    return flagMap;
  }

  @Test
  public void testGroupByNotPushedDown() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      assertOneRow(stmt, "SHOW yb_enable_docdb_groupby_pushdown_infra", "off");

      stmt.execute("CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))"
          + " SPLIT AT VALUES ((1, 3), (2, 2))");
      stmt.execute("INSERT INTO t SELECT k, id, k * 10 + id"
          + " FROM generate_series(1, 3) k, generate_series(1, 4) id");
      stmt.execute("SET yb_enable_docdb_groupby_pushdown = on");
      stmt.execute("SET enable_hashagg = off");

      // The hint keeps the plan a GroupAggregate directly over the primary key scan, the shape
      // that is pushed down when the AutoFlag is on, so only the AutoFlag can block it.
      String query = "/*+ IndexScan(t t_pkey) */"
          + " SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k";
      String plan = getQueryPlanString(stmt, query);
      assertTrue("Expected a GroupAggregate plan: " + plan, plan.contains("GroupAggregate"));
      assertTrue("Expected a primary key scan: " + plan, plan.contains("Index Scan using t_pkey"));
      assertFalse("Expected no Sort: " + plan, plan.contains("Sort"));
      assertFalse("Expected no pushdown: " + plan, plan.contains("Partial Aggregate: true"));
      assertRowList(stmt, query, Arrays.asList(
          new Row(1, 50L, 4L),
          new Row(2, 90L, 4L),
          new Row(3, 130L, 4L)));
    }
  }
}
