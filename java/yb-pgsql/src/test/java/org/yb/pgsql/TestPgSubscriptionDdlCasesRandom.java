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

import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;

import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Random;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Transactions of random DDL and DML from several publisher sessions.  At the end of each round
 * both sides must have the same schema and rows.
 *
 * YB_SUB_DDL_SEED repeats a run's statements, though not how its sessions interleave.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionDdlCasesRandom extends BasePgSubscriptionDdlCasesTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionDdlCasesRandom.class);

  private static final int SESSIONS = 4;
  private static final int ROUNDS = 4;
  private static final int TRANSACTIONS = BuildTypeUtil.nonTsanVsTsan(40, 10);

  private final AtomicInteger names = new AtomicInteger();
  private final AtomicInteger committed = new AtomicInteger();
  private final AtomicInteger failed = new AtomicInteger();

  public TestPgSubscriptionDdlCasesRandom(String mode) {
    super(mode);
  }

  private String pick(Random random, Connection conn, String query) throws Exception {
    List<List<String>> rows = fetchRows(conn, query);
    return rows.isEmpty() ? null : rows.get(random.nextInt(rows.size())).get(0);
  }

  /** One of the session's own tables, or the one they share. */
  private String pickTable(Random random, Connection conn, int session) throws Exception {
    return pick(random, conn, "SELECT relname FROM pg_class WHERE relnamespace = 'c'::regnamespace "
                              + "AND relkind = 'r' AND (relname = 'shared' OR relname LIKE 's"
                              + session + "\\_%')");
  }

  private String pickColumn(Random random, Connection conn, String table) throws Exception {
    return pick(random, conn, "SELECT attname FROM pg_attribute WHERE attrelid = 'c." + table
                              + "'::regclass AND attnum > 0 AND NOT attisdropped "
                              + "AND attname <> 'id'");
  }

  /** A statement that fits the tables as the session sees them, or null. */
  private String randomStatement(Random random, Connection conn, int session) throws Exception {
    String table = pickTable(random, conn, session);
    String column = pickColumn(random, conn, table);
    int name = names.incrementAndGet();
    int kind = random.nextInt(100);

    if (kind < 35) {
      return "INSERT INTO c." + table + " (id) SELECT " + (name * 10)
             + " + g FROM generate_series(1, " + (1 + random.nextInt(5)) + ") g";
    } else if (kind < 50 && column != null) {
      return "UPDATE c." + table + " SET " + column + " = '" + name + "' WHERE id % 3 = "
             + random.nextInt(3);
    } else if (kind < 57) {
      return "DELETE FROM c." + table + " WHERE id % 7 = " + random.nextInt(7);
    } else if (kind < 67) {
      return "ALTER TABLE c." + table + " ADD COLUMN c" + name
             + (random.nextBoolean() ? " INT" : " TEXT DEFAULT 'd" + name + "'");
    } else if (kind < 72 && column != null) {
      return "ALTER TABLE c." + table + " DROP COLUMN " + column;
    } else if (kind < 76 && column != null) {
      return "ALTER TABLE c." + table + " RENAME COLUMN " + column + " TO c" + name;
    } else if (kind < 82 && column != null) {
      return "CREATE INDEX i" + name + " ON c." + table + " (" + column + ")";
    } else if (kind < 85) {
      String index = pick(random, conn, "SELECT indexrelid::regclass FROM pg_index "
                                        + "WHERE NOT indisprimary AND indrelid = 'c." + table
                                        + "'::regclass");
      return index == null ? null : "DROP INDEX " + index;
    } else if (kind < 88) {
      return "TRUNCATE c." + table;
    } else if (kind < 95) {
      return "CREATE TABLE c.s" + session + "_" + name + " (id INT PRIMARY KEY, a INT, b TEXT)";
    } else if (!table.equals("shared")) {
      return "DROP TABLE c." + table;
    }
    return null;
  }

  private void randomTransaction(Random random, Connection conn, int session) throws Exception {
    List<String> statements = new ArrayList<>();
    try {
      boolean savepoint = false;
      int count = 1 + random.nextInt(6);
      for (int i = 0; i < count; i++) {
        String sql = randomStatement(random, conn, session);
        if (random.nextInt(8) == 0) {
          sql = savepoint ? (random.nextBoolean() ? "ROLLBACK TO s" : "RELEASE s") : "SAVEPOINT s";
          savepoint = sql.equals("SAVEPOINT s") || sql.equals("ROLLBACK TO s");
        }
        if (sql != null) {
          statements.add(sql);
          exec(conn, sql);
        }
      }
      if (random.nextInt(10) == 0) {
        conn.rollback();
      } else {
        conn.commit();
        committed.incrementAndGet();
        LOG.info("session {} committed: {}", session, String.join("; ", statements));
      }
    } catch (SQLException e) {
      // Sessions conflict with each other.
      failed.incrementAndGet();
      LOG.info("session {} failed: {}: {}", session, String.join("; ", statements),
               e.getMessage());
      // A backend exits when it can't roll back to a savepoint of an aborted transaction.
      if (!conn.isClosed()) {
        conn.rollback();
      }
    }
  }

  private void runRandom(boolean killWorker) throws Exception {
    String fromEnv = System.getenv("YB_SUB_DDL_SEED");
    long seed = fromEnv != null ? Long.parseLong(fromEnv) : System.nanoTime();
    LOG.info("Random seed: YB_SUB_DDL_SEED={}", seed);
    if (killWorker) {
      // A worker killed during a COMMIT counts it as an apply error.
      subOptions = "copy_data = false";
    }
    createDatabases(ddl("random"));
    exec(pubConn, "CREATE SCHEMA c");
    exec(pubConn, "CREATE TABLE c.shared (id INT PRIMARY KEY, a INT, b TEXT)");
    for (int i = 1; i <= SESSIONS; i++) {
      exec(pubConn, "CREATE TABLE c.s" + i + "_0 (id INT PRIMARY KEY, a INT, b TEXT)");
    }
    assertNull(catchUp());

    for (int round = 1; round <= ROUNDS; round++) {
      List<Throwable> errors = Collections.synchronizedList(new ArrayList<>());
      AtomicBoolean done = new AtomicBoolean();
      if (!mode.equals(LIVE)) {
        exec(subConn, "ALTER SUBSCRIPTION " + subName + " DISABLE");
        TestUtils.waitFor(() -> !workerAliveOnAnyNode(), 60000, 100);
      }
      List<Thread> sessions = new ArrayList<>();
      for (int i = 1; i <= SESSIONS; i++) {
        final int session = i;
        final Random random = new Random(seed + 1000 * round + session);
        Thread thread = new Thread(() -> {
          try {
            for (int t = 0; t < TRANSACTIONS; t++) {
              try (Connection conn = connect(pubDb)) {
                conn.setAutoCommit(false);
                randomTransaction(random, conn, session);
              }
            }
          } catch (Throwable e) {
            errors.add(e);
          }
        });
        thread.start();
        sessions.add(thread);
      }
      Random killRandom = new Random(seed - round);
      Thread killer = new Thread(() -> {
        try {
          while (killWorker && !done.get()) {
            Thread.sleep(500 + killRandom.nextInt(3000));
            int pid = applyWorkerPid(subConn, subName);
            if (pid > 0) {
              exec(subConn, "SELECT pg_terminate_backend(" + pid + ")");
            }
          }
        } catch (Throwable e) {
          errors.add(e);
        }
      });
      if (mode.equals(LIVE)) {
        killer.start();
      }
      for (Thread thread : sessions) {
        thread.join();
      }
      if (!mode.equals(LIVE)) {
        exec(subConn, "ALTER SUBSCRIPTION " + subName + " ENABLE");
        killer.start();
        Thread.sleep(killWorker ? 20000 : 0);
      }
      done.set(true);
      killer.join();
      assertTrue("round " + round + ": " + errors, errors.isEmpty());

      String stop = catchUp();
      for (int i = 0; i < 5 && stop != null && !stop.contains("stopped"); i++) {
        stop = catchUp();
      }
      assertNull("round " + round + ", seed " + seed, stop);
      assertNull("round " + round + ", seed " + seed, compare());
      LOG.info("Round {}: {} transactions committed, {} failed so far", round, committed.get(),
               failed.get());
    }
    assertTrue("too few transactions committed: " + committed.get(),
               committed.get() > SESSIONS * ROUNDS * TRANSACTIONS / 4);
  }

  @Test
  public void testRandomDdl() throws Exception {
    runRandom(false);
  }

  @Test
  public void testRandomDdlWithWorkerKills() throws Exception {
    runRandom(true);
  }
}
