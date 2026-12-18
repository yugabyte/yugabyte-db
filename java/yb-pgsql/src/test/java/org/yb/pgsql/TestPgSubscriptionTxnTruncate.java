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

import java.util.Arrays;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * TRUNCATE in the same transaction as DML on the truncated table and on others.
 *
 * A YugabyteDB publisher does not send TRUNCATE (#29674): on YugabyteDB it is a table rewrite,
 * which the publisher answers with a publication refresh and no message.  The subscriber keeps the
 * truncated rows, so it diverges, and a later insert of a key the truncate freed fails there for
 * good.  Both are expected failures; the gap is on the publisher, outside the subscriber's layers.
 * A PostgreSQL publisher sends TRUNCATE, and there the subscriber must apply it.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnTruncate extends BasePgSubscriptionTxnConsistencyTest {
  private static final String NOT_SENT =
      "#29674: a YugabyteDB publisher does not send TRUNCATE";

  public TestPgSubscriptionTxnTruncate(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnTruncate(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Test
  public void testTruncateMixedWithDml() throws Exception {
    setUpTables(Arrays.asList("tr", "tr_other"),
                "CREATE TABLE tr (id INT PRIMARY KEY, v INT)",
                "CREATE TABLE tr_other (id INT PRIMARY KEY, v INT)");
    execOnPublisher("INSERT INTO tr SELECT g, g FROM generate_series(1, 50) g");
    execOnPublisher("INSERT INTO tr_other SELECT g, g FROM generate_series(1, 50) g");
    syncAndCheck("seed", "tr", "tr_other");

    // Keys the truncated rows never had: the subscriber keeps the old rows next to the new ones.
    pubTxn("INSERT INTO tr VALUES (1001, 1)",
           "UPDATE tr_other SET v = -v WHERE id <= 10",
           "TRUNCATE tr",
           "INSERT INTO tr SELECT g, -g FROM generate_series(2001, 2005) g");
    execOnPublisher("UPDATE tr_other SET v = 0 WHERE id = 50");
    sync();
    checkSameRows("DML on another table in a transaction with TRUNCATE", "tr_other");
    if (isPgPublisher()) {
      syncAndCheck("TRUNCATE between DML", "tr", "tr_other");
    } else {
      expectFailure(NOT_SENT + "; the truncated rows stay on the subscriber",
                    () -> checkSameRows("TRUNCATE between DML", "tr"));
    }

    // A key the truncate freed: the subscriber still has it, so the insert fails there and the
    // subscription stops applying.  Last, since nothing after it would be applied.
    pubTxn("TRUNCATE tr",
           "INSERT INTO tr VALUES (1, 1)");
    if (isPgPublisher()) {
      syncAndCheck("TRUNCATE then re-insert", "tr", "tr_other");
      // Both tables in one TRUNCATE, then refilled in the same transaction.
      pubTxn("INSERT INTO tr_other VALUES (1001, 1)",
             "TRUNCATE tr, tr_other",
             "INSERT INTO tr_other SELECT g, g FROM generate_series(1, 5) g",
             "INSERT INTO tr VALUES (1, 2)");
      syncAndCheck("TRUNCATE of two tables, refilled", "tr", "tr_other");
    } else {
      expectFailure(NOT_SENT + "; re-inserting a truncated key stops the subscription",
                    () -> syncAndCheck("TRUNCATE then re-insert", "tr", "tr_other"));
    }
  }
}
