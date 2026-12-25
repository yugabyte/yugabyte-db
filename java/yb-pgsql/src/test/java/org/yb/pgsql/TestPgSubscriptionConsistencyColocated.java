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

import java.util.ArrayList;
import java.util.List;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * The tables of the types, indexes and shapes matrices, in colocated databases on both sides,
 * plus a table that opts out of colocation.  All the colocated tables share one tablet, so one
 * subscription's changes to all of them arrive interleaved from it.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyColocated
    extends BasePgSubscriptionSchemaConsistencyTest {

  public TestPgSubscriptionConsistencyColocated(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionConsistencyColocated(boolean pgPublisher, String replicaIdentity,
                                                   String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Override
  protected boolean colocated() {
    return true;
  }

  @Test
  public void testColocated() throws Exception {
    List<Table> tables = new ArrayList<>();
    tables.addAll(TestPgSubscriptionConsistencyTypes.tables());
    tables.addAll(TestPgSubscriptionConsistencyIndexes.tables(true));
    tables.addAll(TestPgSubscriptionConsistencyShapes.tables(true));
    tables.add(optOut());
    runMatrix(tables);
  }

  static Table optOut() {
    String rows = "INSERT INTO copt SELECT i, 'v' || (i % 11) FROM generate_series(%d, %d) i";
    return new Table("copt")
        .ddl("CREATE TABLE copt (k int, v text, PRIMARY KEY (k HASH)) WITH (colocation = false)",
             "CREATE INDEX copt_v ON copt (v HASH)")
        .preload(series(rows, 1, 100))
        .stream(series(rows, 101, 120),
                "UPDATE copt SET v = v || 'u' WHERE k % 3 = 0",
                "UPDATE copt SET k = k + 1000 WHERE k % 10 = 1",
                "DELETE FROM copt WHERE k % 7 = 0")
        .probe("copt_v", "SELECT k FROM copt WHERE v IN ('v4', 'v4u')");
  }
}
