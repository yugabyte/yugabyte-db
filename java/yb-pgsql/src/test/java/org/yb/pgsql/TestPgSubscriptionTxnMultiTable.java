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

import static org.yb.AssertionWrappers.fail;

import java.sql.Connection;
import java.sql.SQLException;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;

/**
 * Transactions that span tables, and transactions that never commit or that interleave with
 * others: the subscriber must apply each committed one whole, in commit order, and nothing of the
 * rest.
 *
 * logical_decoding_work_mem is at its minimum (64kB), so a PostgreSQL publisher spills a large
 * transaction, or streams it in progress where the subscription asks for streaming, before it
 * knows whether it commits.  A YugabyteDB publisher decodes only committed transactions.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnMultiTable extends BasePgSubscriptionTxnConsistencyTest {
  /**
   * #17657: at COMMIT a YugabyteDB publisher runs a deferred foreign key check with the key a row
   * was inserted with, even after the transaction changed that key (here through ON DELETE SET
   * NULL) and deleted the row it pointed to; PostgreSQL skips checks of overwritten row versions.
   * Publisher-side YSQL, outside the subscriber's layers.
   */
  private static final String PUBLISHER_REFUSES_DEFERRED_SET_NULL =
      "#17657: a YSQL publisher checks a deferred FK on a key the transaction overwrote";

  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionTxnMultiTable.class);

  public TestPgSubscriptionTxnMultiTable(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnMultiTable(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Override
  protected List<String> extraPgConf() {
    return Arrays.asList("logical_decoding_work_mem=64kB");
  }

  /**
   * Parent, child and grandchild tables with foreign keys on both sides.  Cascades run on the
   * publisher, which sends the rows they change; the subscriber's own foreign keys do not fire
   * during apply, so the cascaded deletes arrive as plain deletes, after the parent's.
   */
  @Test
  public void testForeignKeysAndCascades() throws Exception {
    setUpTables(Arrays.asList("par", "chi", "gra"),
                "CREATE TABLE par (id INT PRIMARY KEY, v TEXT)",
                "CREATE TABLE chi (id INT PRIMARY KEY, "
                + "pid INT REFERENCES par (id) ON DELETE CASCADE ON UPDATE CASCADE, v TEXT)",
                "CREATE INDEX chi_pid ON chi (pid ASC)",
                "CREATE TABLE gra (id INT PRIMARY KEY, "
                + "cid INT REFERENCES chi (id) ON DELETE SET NULL "
                + "DEFERRABLE INITIALLY DEFERRED, v TEXT)",
                "CREATE INDEX gra_cid ON gra (cid ASC)");
    String[] tables = {"par", "chi", "gra"};

    // A family in one transaction, children first: the deferred key allows it on the publisher.
    pubTxn("INSERT INTO gra VALUES (1, 1, 'g1'), (2, 2, 'g2')",
           "INSERT INTO par SELECT g, 'p' || g FROM generate_series(1, 20) g",
           "INSERT INTO chi SELECT g, (g % 20) + 1, 'c' || g FROM generate_series(1, 100) g",
           "INSERT INTO gra SELECT g, g - 100, 'g' || g FROM generate_series(103, 200) g");
    syncAndCheck("insert parents, children and grandchildren together", tables);

    // ON DELETE CASCADE into chi, then SET NULL into gra.
    pubTxn("DELETE FROM par WHERE id = 1");
    pubTxn("DELETE FROM par WHERE id IN (2, 3)",
           "INSERT INTO par VALUES (2, 'p2 again')",
           "INSERT INTO chi VALUES (1001, 2, 'new child of p2')");
    syncAndCheck("cascading deletes", tables);

    // ON UPDATE CASCADE: a parent key update rewrites its children's foreign key.
    pubTxn("UPDATE par SET id = 1004 WHERE id = 4");
    pubTxn("UPDATE par SET id = 1005 WHERE id = 5",
           "UPDATE chi SET v = v || ' moved' WHERE pid = 1005",
           "UPDATE par SET id = 5 WHERE id = 1005");
    syncAndCheck("cascading key updates", tables);

    // Children moving between parents, and a parent emptied and deleted in the same transaction.
    pubTxn("UPDATE chi SET pid = 7 WHERE pid = 6",
           "DELETE FROM par WHERE id = 6",
           "UPDATE gra SET cid = NULL WHERE cid IN (SELECT id FROM chi WHERE pid = 8)",
           "DELETE FROM chi WHERE pid = 8",
           "DELETE FROM par WHERE id = 8");
    // Every table in one transaction, each changed more than once.  The grandchild is inserted
    // under a child that the parent's delete then cascades away, nulling the grandchild's key.
    String[] oneTxn = {
        "INSERT INTO par VALUES (100, 'p100')",
        "INSERT INTO chi VALUES (2000, 100, 'c2000'), (2001, 100, 'c2001')",
        "INSERT INTO gra VALUES (3000, 2000, 'g3000')",
        "UPDATE chi SET pid = 9 WHERE id = 2001",
        "UPDATE par SET v = 'p100 updated' WHERE id = 100",
        "DELETE FROM par WHERE id = 100",
        "UPDATE gra SET v = 'orphaned' WHERE id = 3000"};
    if (isPgPublisher()) {
      pubTxn(oneTxn);
    } else {
      expectFailure(PUBLISHER_REFUSES_DEFERRED_SET_NULL, () -> {
        try {
          pubTxn(oneTxn);
        } catch (SQLException e) {
          fail("the publisher refused the transaction: " + e.getMessage());
        }
      });
    }
    // The same, with the grandchild inserted only under the child that survives.
    pubTxn("INSERT INTO par VALUES (101, 'p101')",
           "INSERT INTO chi VALUES (2100, 101, 'c2100'), (2101, 101, 'c2101')",
           "INSERT INTO gra VALUES (3100, 2101, 'g3100')",
           "UPDATE chi SET pid = 9 WHERE id = 2101",
           "UPDATE par SET v = 'p101 updated' WHERE id = 101",
           "DELETE FROM par WHERE id = 101",
           "UPDATE gra SET v = 'kept' WHERE id = 3100");
    syncAndCheck("multi-table transactions", tables);
  }

  /** Transactions that do not commit leave nothing on the subscriber, however they end. */
  @Test
  public void testAbortedTransactions() throws Exception {
    runAbortedTransactions("copy_data = false, streaming = off");
  }

  /** As testAbortedTransactions; a PostgreSQL publisher streams the large one before its abort. */
  @Test
  public void testAbortedTransactionsStreaming() throws Exception {
    runAbortedTransactions("copy_data = false, streaming = on");
  }

  private void runAbortedTransactions(String withOptions) throws Exception {
    setUpTables(withOptions, Arrays.asList("ab", "ab2"),
                "CREATE TABLE ab (id INT PRIMARY KEY, v INT)",
                "CREATE TABLE ab2 (id INT PRIMARY KEY, v INT)",
                "CREATE INDEX ab_v ON ab (v ASC)");
    execOnPublisher("INSERT INTO ab SELECT g, g FROM generate_series(1, 100) g");
    syncAndCheck("seed", "ab", "ab2");

    pubConn.setAutoCommit(false);
    try {
      exec(pubConn, "INSERT INTO ab VALUES (1001, 1)");
      exec(pubConn, "UPDATE ab SET v = -v WHERE id <= 50");
      exec(pubConn, "INSERT INTO ab2 SELECT g, g FROM generate_series(1, 10) g");
      pubConn.rollback();

      // Past logical_decoding_work_mem, so a PostgreSQL publisher spills it, or streams it, before
      // the abort.
      exec(pubConn, "INSERT INTO ab2 SELECT g, g FROM generate_series(100, 20100) g");
      exec(pubConn, "DELETE FROM ab WHERE id > 10");
      pubConn.rollback();

      // A statement fails, so the transaction can only roll back.
      exec(pubConn, "INSERT INTO ab VALUES (1002, 2)");
      try {
        exec(pubConn, "INSERT INTO ab VALUES (1, 1)");
      } catch (Exception e) {
        LOG.info("The duplicate failed as intended: {}", e.getMessage());
      }
    } finally {
      // Turning autocommit on would commit what a failed statement left open.
      pubConn.rollback();
      pubConn.setAutoCommit(true);
    }
    // A committed transaction between aborted ones.
    pubTxn("UPDATE ab SET v = v + 1000 WHERE id BETWEEN 60 AND 70");
    syncAndCheck("aborted transactions", "ab", "ab2");
  }

  /**
   * Three publisher sessions with transactions open at once, committing in a different order each
   * round, and the third sometimes rolling back.  Their changes interleave on the publisher but
   * must be applied one whole transaction at a time, in commit order.
   */
  @Test
  public void testInterleavedSessions() throws Exception {
    setUpTables(Arrays.asList("il", "il2"),
                "CREATE TABLE il (id INT PRIMARY KEY, v INT, who TEXT)",
                "CREATE TABLE il2 (id INT PRIMARY KEY, v INT)",
                "CREATE INDEX il_who ON il (who ASC)");
    execOnPublisher("INSERT INTO il SELECT g, 0, 'seed' FROM generate_series(1, 100) g");
    syncAndCheck("seed", "il", "il2");

    try (Connection a = newPublisherConnection();
         Connection b = newPublisherConnection();
         Connection c = newPublisherConnection()) {
      for (Connection conn : new Connection[] {a, b, c}) {
        conn.setAutoCommit(false);
      }
      for (int round = 0; round < 20; round++) {
        int base = 1000 + round * 100;
        exec(a, "INSERT INTO il VALUES (" + base + ", 1, 'a')");
        exec(b, "INSERT INTO il VALUES (" + (base + 1) + ", 1, 'b')");
        exec(a, "UPDATE il SET v = v + 1, who = 'a' WHERE id = " + (round + 1));
        exec(c, "INSERT INTO il2 VALUES (" + base + ", " + round + ")");
        exec(b, "UPDATE il SET v = v + 10, who = 'b' WHERE id = " + (round + 50));
        exec(b, "INSERT INTO il2 VALUES (" + (base + 1) + ", " + round + ")");
        if (round > 0) {
          exec(a, "DELETE FROM il WHERE id = " + (base + 1 - 100));
        }
        // Commit in a different order each round.
        Connection[] order = round % 3 == 0 ? new Connection[] {b, c, a}
                             : round % 3 == 1 ? new Connection[] {c, a, b}
                             : new Connection[] {a, b, c};
        for (Connection conn : order) {
          if (round % 7 == 3 && conn == c) {
            conn.rollback();
          } else {
            conn.commit();
          }
        }
      }
    }
    syncAndCheck("interleaved sessions", "il", "il2");
  }

  /**
   * Rows that take their keys from a sequence or an identity column.  Sequence state itself is
   * not replicated; the rows carry the publisher's values, gaps from rolled-back transactions
   * included.
   */
  @Test
  public void testSequences() throws Exception {
    setUpTables(Arrays.asList("sq", "idn"),
                "CREATE TABLE sq (id BIGSERIAL PRIMARY KEY, v INT)",
                "CREATE TABLE idn (id INT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, v INT)");
    for (int i = 0; i < 20; i++) {
      pubTxn("INSERT INTO sq (v) SELECT g FROM generate_series(1, " + (i + 1) + ") g",
             "INSERT INTO idn (v) VALUES (" + i + ")",
             "UPDATE sq SET v = -v WHERE id = currval('sq_id_seq')");
    }
    pubConn.setAutoCommit(false);
    try {
      exec(pubConn, "INSERT INTO sq (v) SELECT g FROM generate_series(1, 50) g");
      exec(pubConn, "INSERT INTO idn (v) VALUES (-1)");
    } finally {
      pubConn.rollback();
      pubConn.setAutoCommit(true);
    }
    pubTxn("SELECT setval('sq_id_seq', 100000)",
           "INSERT INTO sq (v) VALUES (100000)",
           "DELETE FROM sq WHERE id % 7 = 0");
    syncAndCheck("sequence-generated keys", "sq", "idn");
  }
}
