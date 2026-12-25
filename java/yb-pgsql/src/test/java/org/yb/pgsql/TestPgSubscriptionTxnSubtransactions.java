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

import java.sql.Connection;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * Subtransactions, and transactions far larger than the apply worker's write buffer or small
 * enough to batch many together.
 *
 * The publisher's reorder buffer limit is at its minimum (64kB), so it has to spill a transaction
 * of any size, or stream it in progress where the subscription asks for streaming.  A PostgreSQL
 * publisher reads it from logical_decoding_work_mem, a YugabyteDB one from
 * yb_reorderbuffer_max_memory_kb.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnSubtransactions extends BasePgSubscriptionTxnConsistencyTest {
  public TestPgSubscriptionTxnSubtransactions(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnSubtransactions(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Override
  protected List<String> extraPgConf() {
    return Arrays.asList("logical_decoding_work_mem=64kB", "yb_reorderbuffer_max_memory_kb=64");
  }

  @Test
  public void testSavepoints() throws Exception {
    runSavepoints("copy_data = false, streaming = off");
  }

  @Test
  public void testSavepointsStreaming() throws Exception {
    runSavepoints("copy_data = false, streaming = on");
  }

  private void runSavepoints(String withOptions) throws Exception {
    setUpTables(withOptions, Arrays.asList("sp", "sp2"),
                "CREATE TABLE sp (id INT PRIMARY KEY, v INT, t TEXT)",
                "CREATE INDEX sp_v ON sp (v ASC)",
                "CREATE TABLE sp2 (id INT PRIMARY KEY, v INT)");
    execOnPublisher("INSERT INTO sp SELECT g, g, 'r' || g FROM generate_series(1, 100) g");
    syncAndCheck("seed", "sp", "sp2");

    pubTxn("SAVEPOINT a",
           "INSERT INTO sp VALUES (1001, 1, 'kept')",
           "RELEASE SAVEPOINT a");
    pubTxn("SAVEPOINT a",
           "INSERT INTO sp VALUES (1002, 1, 'rolled back')",
           "UPDATE sp SET v = -v WHERE id <= 10",
           "ROLLBACK TO SAVEPOINT a",
           "INSERT INTO sp VALUES (1003, 1, 'after the rollback')");
    // Nested: the rollback to b undoes c's work as well as b's.
    pubTxn("SAVEPOINT a",
           "INSERT INTO sp VALUES (1004, 1, 'a')",
           "SAVEPOINT b",
           "UPDATE sp SET t = 'b' WHERE id = 1004",
           "SAVEPOINT c",
           "DELETE FROM sp WHERE id = 1004",
           "INSERT INTO sp2 VALUES (1, 1)",
           "ROLLBACK TO SAVEPOINT b",
           "SAVEPOINT d",
           "UPDATE sp SET t = 'd' WHERE id = 1004",
           "RELEASE SAVEPOINT a");
    // The same row in the outer transaction and in a rolled-back subtransaction.
    pubTxn("UPDATE sp SET v = 500 WHERE id = 50",
           "SAVEPOINT a",
           "UPDATE sp SET v = 5000 WHERE id = 50",
           "DELETE FROM sp WHERE id = 51",
           "ROLLBACK TO SAVEPOINT a",
           "UPDATE sp SET t = 'outer' WHERE id = 50");
    // A key inserted in a rolled-back subtransaction, then inserted again.
    pubTxn("SAVEPOINT a",
           "INSERT INTO sp VALUES (1005, 1, 'first')",
           "ROLLBACK TO SAVEPOINT a",
           "INSERT INTO sp VALUES (1005, 2, 'second')");
    // Everything rolled back to the first savepoint: only the outer row stays.
    pubTxn("INSERT INTO sp2 VALUES (2, 2)",
           "SAVEPOINT a",
           "INSERT INTO sp2 VALUES (3, 3)",
           "SAVEPOINT b",
           "INSERT INTO sp2 VALUES (4, 4)",
           "ROLLBACK TO SAVEPOINT a");
    syncAndCheck("savepoints", "sp", "sp2");

    // An error inside a subtransaction, recovered with ROLLBACK TO, as a client library would.
    pubConn.setAutoCommit(false);
    try {
      exec(pubConn, "INSERT INTO sp VALUES (1006, 1, 'before the error')");
      exec(pubConn, "SAVEPOINT a");
      try {
        exec(pubConn, "INSERT INTO sp VALUES (1, 1, 'duplicate')");
      } catch (Exception e) {
        exec(pubConn, "ROLLBACK TO SAVEPOINT a");
      }
      exec(pubConn, "INSERT INTO sp VALUES (1007, 1, 'after the error')");
      pubConn.commit();
    } finally {
      pubConn.rollback();
      pubConn.setAutoCommit(true);
    }
    // PL/pgSQL exception blocks are subtransactions too.
    execOnPublisher("DO $$ BEGIN "
                    + "FOR i IN 1..20 LOOP "
                    + "BEGIN "
                    + "INSERT INTO sp VALUES (2000 + i, i, 'plpgsql'); "
                    + "IF i % 3 = 0 THEN INSERT INTO sp VALUES (1, 1, 'dup'); END IF; "
                    + "EXCEPTION WHEN unique_violation THEN NULL; "
                    + "END; "
                    + "END LOOP; END $$");
    syncAndCheck("subtransactions ended by errors", "sp", "sp2");

    // Many subtransactions in one transaction, every third rolled back.
    List<String> stmts = new ArrayList<>();
    for (int i = 0; i < 200; i++) {
      stmts.add("SAVEPOINT s" + i);
      stmts.add("INSERT INTO sp2 VALUES (" + (100 + i) + ", " + i + ")");
      stmts.add("UPDATE sp SET v = v + 1 WHERE id = " + (1 + i % 100));
      if (i % 3 == 0) {
        stmts.add("ROLLBACK TO SAVEPOINT s" + i);
      }
    }
    pubTxn(stmts.toArray(new String[0]));
    syncAndCheck("200 subtransactions", "sp", "sp2");

    // Subtransactions big enough to spill or stream: one rolled back, one kept.
    pubTxn("SAVEPOINT big",
           "INSERT INTO sp2 SELECT g, g FROM generate_series(10000, 30000) g",
           "ROLLBACK TO SAVEPOINT big",
           "INSERT INTO sp2 VALUES (5, 5)",
           "SAVEPOINT big2",
           "INSERT INTO sp2 SELECT g, -g FROM generate_series(40000, 60000) g",
           "UPDATE sp2 SET v = 0 WHERE id BETWEEN 40000 AND 40100",
           "RELEASE SAVEPOINT big2",
           "SAVEPOINT small",
           "DELETE FROM sp2 WHERE id BETWEEN 50000 AND 50100",
           "ROLLBACK TO SAVEPOINT small");
    syncAndCheck("large subtransactions", "sp", "sp2");
  }

  /**
   * One transaction many times the worker's write buffer (ysql_session_max_batch_size), changing
   * the same rows more than once, then a burst of tiny transactions that the worker applies many
   * to a batch.
   */
  @Test
  public void testLargeAndTinyTransactions() throws Exception {
    setUpTables(Arrays.asList("lg", "tiny"),
                "CREATE TABLE lg (id INT PRIMARY KEY, v INT, pad TEXT)",
                "CREATE INDEX lg_v ON lg (v ASC)",
                "CREATE TABLE tiny (id INT PRIMARY KEY, n INT)");

    pubTxn("INSERT INTO lg SELECT g, g, repeat('x', 100) FROM generate_series(1, 20000) g",
           "UPDATE lg SET v = -v WHERE id % 2 = 0",
           "DELETE FROM lg WHERE id % 5 = 0",
           "UPDATE lg SET id = id + 100000 WHERE id % 7 = 0",
           "INSERT INTO lg SELECT g, g, 'back' FROM generate_series(1, 20000) g "
           + "WHERE g % 5 = 0 AND g % 7 <> 0");
    syncAndCheck("one transaction past the write buffer", "lg");

    // A burst from several sessions at once, so that the worker has a backlog to batch.
    int sessions = 4;
    int perSession = 300;
    List<Thread> threads = new ArrayList<>();
    List<Exception> errors = new ArrayList<>();
    for (int s = 0; s < sessions; s++) {
      final int session = s;
      Thread t = new Thread(() -> {
        try (Connection conn = newPublisherConnection()) {
          for (int i = 0; i < perSession; i++) {
            int id = session * perSession + i;
            exec(conn, "INSERT INTO tiny VALUES (" + id + ", 0)");
            if (i % 2 == 1) {
              exec(conn, "UPDATE tiny SET n = n + 1 WHERE id = " + (id - 1));
            }
            if (i % 10 == 9) {
              exec(conn, "DELETE FROM tiny WHERE id = " + (id - 5));
            }
          }
        } catch (Exception e) {
          synchronized (errors) {
            errors.add(e);
          }
        }
      });
      threads.add(t);
      t.start();
    }
    for (Thread t : threads) {
      t.join();
    }
    if (!errors.isEmpty()) {
      throw errors.get(0);
    }
    syncAndCheck("bursts of tiny transactions", "tiny", "lg");
  }

  // Covers the flag's default (off).
  @Override
  protected boolean enableReadCommitted() {
    return false;
  }
}
