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

import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Runs tests that push down many WHERE clauses, with DocDB walking the expression tree to evaluate
 * them. DocDB does that when ysql_docdb_pg_compiled_exprs is off, and for clauses it can't compile.
 * TestPgRegressDml and TestPgRegressPushdown run the same tests on the compiled path, which is on
 * by default. yb.orig.tree_walk_where checks the results that differ between the two paths.
 * The flag is set on tservers only, so catalog reads on the master still use the compiled path.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressPushdownTreeWalk extends BasePgRegressTest {
  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    flags.put("ysql_docdb_pg_compiled_exprs", "false");
    return flags;
  }

  @Test
  public void testPgRegressPushdownTreeWalk() throws Exception {
    runPgRegressTest("yb_dml_serial_schedule");
  }

  @Test
  public void testPgRegressPushdownTreeWalkWhere() throws Exception {
    runPgRegressTest("yb_pg_pushdown_tree_walk_schedule");
  }
}
