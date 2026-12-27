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

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/** Replicated DDL on indexes, types, functions, views, privileges and other objects. */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionDdlCasesObjects extends BasePgSubscriptionDdlCasesTest {
  public TestPgSubscriptionDdlCasesObjects(String mode) {
    super(mode);
  }

  /** An index build that fails on the publisher leaves an invalid index there. */
  @Test
  public void testInvalidIndexes() throws Exception {
    String[] duplicate = {"CREATE TABLE t (id INT PRIMARY KEY, a INT)",
                          "INSERT INTO t VALUES (1, 1), (2, 1)"};
    String failedBuild = FAILS + "CREATE UNIQUE INDEX CONCURRENTLY i ON t (a)";
    runCases(
        ddl("drop an invalid index").setup(duplicate).run(
            failedBuild, "DROP INDEX i", "INSERT INTO t VALUES (3, 3)"),
        ddl("drop an invalid index if it exists").setup(duplicate).run(
            failedBuild, "DROP INDEX IF EXISTS i", "INSERT INTO t VALUES (3, 3)"),
        ddl("reindex an invalid index").setup(duplicate).run(
            failedBuild, "DELETE FROM t WHERE id = 2", "REINDEX INDEX i",
            "INSERT INTO t VALUES (3, 3)").stops(
            "REINDEX is not replicated", "CREATE UNIQUE INDEX i ON c.t (a)"),
        ddl("rename an invalid index").setup(duplicate).run(
            failedBuild, "ALTER INDEX i RENAME TO j", "DROP INDEX j",
            "INSERT INTO t VALUES (3, 3)"),
        ddl("an invalid index takes a derived name").setup(duplicate).run(
            FAILS + "CREATE UNIQUE INDEX CONCURRENTLY ON t (a)", "CREATE INDEX ON t (a)",
            "DROP INDEX t_a_idx1", "DROP INDEX t_a_idx", "INSERT INTO t VALUES (3, 3)"),
        ddl("an invalid index goes with its table").setup(duplicate).run(
            failedBuild, "DROP TABLE t"),
        ddl("reindex a valid index").setup(duplicate).run(
            "CREATE INDEX i ON t (a)", FAILS + "REINDEX INDEX i", FAILS + "REINDEX TABLE t",
            "INSERT INTO t VALUES (3, 3)"));
  }
}
