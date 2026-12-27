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
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;

/**
 * Several changes to the same row, or to rows that share a unique value, inside one transaction.
 * The apply worker replays them one change at a time, in the publisher's order, and with write
 * buffering it holds them in one batch: a later change must see the earlier ones, whatever the
 * replica identity leaves out of the old tuple.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnSameRow extends BasePgSubscriptionTxnConsistencyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionTxnSameRow.class);

  public TestPgSubscriptionTxnSameRow(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnSameRow(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  /** Inserts, updates and deletes of one row, in every order one transaction can hold them. */
  @Test
  public void testSameRowSequences() throws Exception {
    setUpTables(Arrays.asList("s"),
                "CREATE TABLE s (id INT PRIMARY KEY, v INT, t TEXT)");
    // Rows the transactions below start from.
    execOnPublisher("INSERT INTO s SELECT g, g, 'r' || g FROM generate_series(1, 200) g");
    syncAndCheck("seed", "s");

    pubTxn("INSERT INTO s VALUES (1001, 1, 'new')",
           "UPDATE s SET v = 2, t = 'upd' WHERE id = 1001",
           "DELETE FROM s WHERE id = 1001");
    pubTxn("INSERT INTO s VALUES (1002, 1, 'new')",
           "UPDATE s SET v = 2 WHERE id = 1002",
           "UPDATE s SET t = 'upd2' WHERE id = 1002");
    pubTxn("DELETE FROM s WHERE id = 3",
           "INSERT INTO s VALUES (3, 33, 'reinserted')");
    pubTxn("DELETE FROM s WHERE id = 4",
           "INSERT INTO s VALUES (4, 44, 'reinserted')",
           "UPDATE s SET v = 444 WHERE id = 4");
    pubTxn("INSERT INTO s VALUES (1005, 1, 'first')",
           "DELETE FROM s WHERE id = 1005",
           "INSERT INTO s VALUES (1005, 2, 'second')");
    syncAndCheck("insert/update/delete of one row", "s");

    // Updates that end where they started: the net change is nothing, but each one is sent.
    pubTxn("UPDATE s SET v = 600 WHERE id = 6",
           "UPDATE s SET v = 6 WHERE id = 6");
    pubTxn("UPDATE s SET t = 'x' WHERE id = 7",
           "UPDATE s SET v = 70 WHERE id = 7",
           "UPDATE s SET t = 'r7', v = 7 WHERE id = 7");
    pubTxn("UPDATE s SET v = v WHERE id = 8");
    pubTxn("UPDATE s SET t = NULL WHERE id = 9",
           "UPDATE s SET t = 'r9' WHERE id = 9");
    syncAndCheck("updates back to the original value", "s");

    // Many rows, each changed several times.
    pubTxn("UPDATE s SET v = v + 1 WHERE id BETWEEN 100 AND 199",
           "UPDATE s SET v = v * 2 WHERE id BETWEEN 150 AND 199",
           "DELETE FROM s WHERE id BETWEEN 100 AND 199 AND id % 3 = 0",
           "INSERT INTO s SELECT g, -g, 'back' FROM generate_series(100, 199) g "
           + "WHERE g % 3 = 0 AND g % 2 = 0",
           "UPDATE s SET t = t || '!' WHERE id BETWEEN 100 AND 199 AND id % 5 = 0");
    syncAndCheck("multi-row updates of the same rows", "s");

    // The same row in many transactions in a row, which a batch applies together.
    for (int i = 0; i < 50; i++) {
      execOnPublisher("UPDATE s SET v = " + i + ", t = 'loop" + i + "' WHERE id = 10");
    }
    for (int i = 0; i < 20; i++) {
      execOnPublisher(i % 2 == 0 ? "DELETE FROM s WHERE id = 11"
                                 : "INSERT INTO s VALUES (11, " + i + ", 'again')");
    }
    syncAndCheck("one row in consecutive transactions", "s");
  }

  /** Primary key updates: chains, cycles back to the start, swaps and shifts. */
  @Test
  public void testPrimaryKeyUpdates() throws Exception {
    setUpTables(Arrays.asList("p", "pc"),
                "CREATE TABLE p (id INT PRIMARY KEY, v INT, t TEXT)",
                "CREATE INDEX p_v ON p (v ASC)",
                "CREATE TABLE pc (a INT, b TEXT, v INT, PRIMARY KEY (a ASC, b ASC))");
    execOnPublisher("INSERT INTO p SELECT g, g, 'r' || g FROM generate_series(1, 100) g");
    execOnPublisher("INSERT INTO pc SELECT g, 'k' || g, g FROM generate_series(1, 20) g");
    syncAndCheck("seed", "p", "pc");

    pubTxn("UPDATE p SET id = 1001 WHERE id = 1",
           "UPDATE p SET id = 1002 WHERE id = 1001",
           "UPDATE p SET id = 1003 WHERE id = 1002");
    pubTxn("UPDATE p SET id = 1010 WHERE id = 10",
           "UPDATE p SET id = 10 WHERE id = 1010");
    pubTxn("UPDATE p SET id = -20 WHERE id = 20",
           "UPDATE p SET id = 20 WHERE id = 21",
           "UPDATE p SET id = 21 WHERE id = -20");
    pubTxn("UPDATE p SET id = id + 1000 WHERE id BETWEEN 30 AND 39");
    pubTxn("UPDATE p SET id = 1041, v = -41 WHERE id = 40",
           "UPDATE p SET t = 'moved' WHERE id = 1041",
           "DELETE FROM p WHERE id = 1041",
           "INSERT INTO p VALUES (40, 40, 'r40 again')");
    pubTxn("UPDATE p SET id = 1050 WHERE id = 50",
           "INSERT INTO p VALUES (50, 5050, 'took the old key')");
    pubTxn("UPDATE p SET id = 60, v = 600 WHERE id = 60");
    syncAndCheck("single-column key updates", "p");

    pubTxn("UPDATE pc SET b = 'moved' WHERE a = 1",
           "UPDATE pc SET a = 101 WHERE a = 1",
           "UPDATE pc SET a = 1, b = 'k1' WHERE a = 101");
    pubTxn("UPDATE pc SET b = b || '_x' WHERE a BETWEEN 5 AND 9",
           "DELETE FROM pc WHERE a = 7",
           "INSERT INTO pc VALUES (7, 'k7', 77)");
    syncAndCheck("composite key updates", "pc");
  }

  /** INSERT ... ON CONFLICT, through both the insert and the conflict path. */
  @Test
  public void testUpserts() throws Exception {
    setUpTables(Arrays.asList("up"),
                "CREATE TABLE up (id INT PRIMARY KEY, v INT, u INT, n INT DEFAULT 0)",
                "CREATE UNIQUE INDEX up_u ON up (u ASC)");
    execOnPublisher("INSERT INTO up SELECT g, g, g, 0 FROM generate_series(1, 100) g");
    syncAndCheck("seed", "up");

    String upsert = "INSERT INTO up (id, v, u) VALUES (%d, %d, %d) "
                    + "ON CONFLICT (id) DO UPDATE SET v = EXCLUDED.v, n = up.n + 1";
    pubTxn(String.format(upsert, 1001, 1, 1001),
           String.format(upsert, 1001, 2, 1001),
           String.format(upsert, 1001, 3, 1001));
    pubTxn(String.format(upsert, 5, 50, 5),
           String.format(upsert, 5, 500, 5));
    pubTxn("INSERT INTO up VALUES (6, 0, 6) ON CONFLICT DO NOTHING",
           "INSERT INTO up VALUES (1006, 0, 1006) ON CONFLICT DO NOTHING",
           "INSERT INTO up VALUES (1006, 1, 1006) ON CONFLICT DO NOTHING");
    pubTxn("INSERT INTO up (id, v, u) SELECT g, -g, g FROM generate_series(90, 110) g "
           + "ON CONFLICT (id) DO UPDATE SET n = up.n + 1, v = EXCLUDED.v");
    pubTxn("INSERT INTO up (id, v, u) VALUES (2000, 7, 7) "
           + "ON CONFLICT (u) DO UPDATE SET v = EXCLUDED.v, n = up.n + 10");
    pubTxn(String.format(upsert, 8, 80, 8),
           "DELETE FROM up WHERE id = 8",
           String.format(upsert, 8, 800, 8));
    pubTxn("INSERT INTO up (id, v, u) VALUES (9, 90, 9) "
           + "ON CONFLICT (id) DO UPDATE SET v = EXCLUDED.v WHERE up.v > 1000");
    syncAndCheck("upserts", "up");
  }

  /** Unique secondary indexes: values moving between rows, and NULLs. */
  @Test
  public void testUniqueIndexes() throws Exception {
    setUpTables(Arrays.asList("uq"),
                "CREATE TABLE uq (id INT PRIMARY KEY, u INT, w TEXT, x INT)",
                "CREATE UNIQUE INDEX uq_u ON uq (u ASC)",
                "CREATE UNIQUE INDEX uq_w ON uq (w ASC)",
                "CREATE UNIQUE INDEX uq_x_pos ON uq (x ASC) WHERE x > 0");
    execOnPublisher("INSERT INTO uq SELECT g, g, 'w' || g, g FROM generate_series(1, 50) g");
    execOnPublisher("INSERT INTO uq SELECT g, NULL, NULL, NULL FROM generate_series(51, 60) g");
    syncAndCheck("seed", "uq");

    // Swaps through a free value, so that no statement ever sees a duplicate.
    pubTxn("UPDATE uq SET u = NULL WHERE id = 1",
           "UPDATE uq SET u = 1 WHERE id = 2",
           "UPDATE uq SET u = 2 WHERE id = 1");
    pubTxn("UPDATE uq SET w = 'tmp' WHERE id = 3",
           "UPDATE uq SET w = 'w3' WHERE id = 4",
           "UPDATE uq SET w = 'w4' WHERE id = 3");
    pubTxn("UPDATE uq SET u = -1 WHERE id = 5",
           "UPDATE uq SET u = 5 WHERE id = 6",
           "UPDATE uq SET u = 6 WHERE id = 7",
           "UPDATE uq SET u = 7 WHERE id = 5");
    // A value freed by a delete and taken by another row in the same transaction.
    pubTxn("DELETE FROM uq WHERE id = 8",
           "UPDATE uq SET u = 8, w = 'w8', x = 8 WHERE id = 51");
    // A value freed by an update and taken by a new row.
    pubTxn("UPDATE uq SET u = 1009, x = -9 WHERE id = 9",
           "INSERT INTO uq VALUES (1009, 9, 'w1009', 9)");
    syncAndCheck("unique values moving between rows", "uq");

    // NULLs: any number may coexist; values come and go.
    pubTxn("UPDATE uq SET u = NULL, w = NULL WHERE id BETWEEN 10 AND 14",
           "UPDATE uq SET u = 10 WHERE id = 52",
           "UPDATE uq SET u = NULL WHERE id = 52",
           "UPDATE uq SET u = 10 WHERE id = 10");
    pubTxn("INSERT INTO uq SELECT g, NULL, NULL, 0 FROM generate_series(1100, 1110) g",
           "UPDATE uq SET x = 0 WHERE id BETWEEN 15 AND 20",
           "UPDATE uq SET x = 15 WHERE id = 1100");
    syncAndCheck("NULLs and the partial index", "uq");

    // A swap in one statement: whether the publisher accepts it is its own business, but if it
    // does, the subscriber gets two row updates whose first collides with the second's old value.
    try {
      pubTxn("UPDATE uq SET u = CASE id WHEN 30 THEN 31 ELSE 30 END WHERE id IN (30, 31)");
      LOG.info("The publisher accepted a one-statement swap of unique values");
    } catch (Exception e) {
      LOG.info("The publisher refused a one-statement swap of unique values: {}", e.getMessage());
    }
    syncAndCheck("one-statement swap", "uq");
  }
}
