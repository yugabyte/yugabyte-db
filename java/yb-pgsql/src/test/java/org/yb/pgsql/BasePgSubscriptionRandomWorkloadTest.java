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

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.fail;

import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.util.BuildTypeUtil;

/**
 * A seeded random workload on the publisher: several sessions run transactions of random size
 * and random mix over tables with secondary, unique and partial indexes and a cascading foreign
 * key.  Between rounds the sessions stop, and the subscriber must hold exactly the publisher's
 * rows, with sound indexes.
 *
 * Each committed transaction also inserts one row into ledger, a table without a primary key, so
 * a transaction applied twice leaves a duplicate there rather than failing on a key.
 *
 * Reproducing a run: the seed is logged as "random workload seed"; set YB_SUB_TXN_SEED to it.
 * Each session draws from its own generator (seed + session), and draws each transaction whole
 * before running it, so a session draws the same transactions whatever conflicts cut short.
 * With more than one session their interleaving, and so which transactions conflict and roll
 * back, does not repeat.  YB_SUB_TXN_SESSIONS=1 makes a run fully repeatable.
 */
public abstract class BasePgSubscriptionRandomWorkloadTest
    extends BasePgSubscriptionTxnConsistencyTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(BasePgSubscriptionRandomWorkloadTest.class);

  protected static final String[] TABLES = {"ra", "rb", "rc", "ledger"};

  private static final int RA_KEYS = 300;
  private static final int RB_KEYS = 50;
  private static final int RC_KEYS = 400;
  private static final String[] RB_K2 = {"a", "b", "c", "d", "e"};

  /** Serialization failure, deadlock, unique and foreign key violations. */
  private static final List<String> CONFLICT_STATES =
      Arrays.asList("40001", "40P01", "23505", "23503");

  /**
   * COMMIT's error when the transaction needed a read restart that no statement reported.  The
   * transaction is aborted.  Matched by message, so that other internal errors fail the test.
   */
  private static final String COMMIT_NEEDS_RESTART =
      "Commit of transaction that requires restart is not allowed";

  private static final long ROUND_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(600000);

  protected BasePgSubscriptionRandomWorkloadTest(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected BasePgSubscriptionRandomWorkloadTest(boolean pgPublisher, String replicaIdentity,
                                                 String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 900;
  }

  protected static long seedFromEnv() {
    String env = System.getenv("YB_SUB_TXN_SEED");
    return env != null && !env.isEmpty() ? Long.parseLong(env) : System.nanoTime();
  }

  protected static int intFromEnv(String name, int dflt) {
    String env = System.getenv(name);
    return env != null && !env.isEmpty() ? Integer.parseInt(env) : dflt;
  }

  protected void setUpWorkloadTables() throws Exception {
    setUpTables(Arrays.asList(TABLES),
        "CREATE TABLE ra (id INT PRIMARY KEY, a INT, b TEXT, u INT, n INT DEFAULT 0)",
        "CREATE INDEX ra_a ON ra (a ASC)",
        "CREATE INDEX ra_b_a ON ra (b ASC, a ASC)",
        "CREATE UNIQUE INDEX ra_u ON ra (u ASC)",
        "CREATE TABLE rb (k1 INT, k2 TEXT, v INT, w TEXT, PRIMARY KEY (k1 ASC, k2 ASC))",
        "CREATE INDEX rb_v ON rb (v ASC)",
        "CREATE UNIQUE INDEX rb_w ON rb (w ASC)",
        "CREATE INDEX rb_v_pos ON rb (v ASC) WHERE v > 0",
        "CREATE TABLE rc (id INT PRIMARY KEY, "
        + "ra_id INT REFERENCES ra (id) ON DELETE CASCADE, payload TEXT)",
        "CREATE INDEX rc_ra ON rc (ra_id ASC)",
        "CREATE TABLE ledger (session INT, seq INT, ops INT)");
  }

  /**
   * Runs rounds of the workload, each sessions x txnsPerSession transactions, and checks the
   * subscriber after each.  duringRound, if not null, runs alongside every round until its
   * sessions finish (the restart test uses it to kill the apply worker); an exception it throws
   * fails the round.
   */
  protected void runWorkload(long seed, int sessions, int rounds, int txnsPerSession,
                             RoundSideTask duringRound) throws Exception {
    LOG.info("random workload seed {} (set YB_SUB_TXN_SEED to repeat it): {} sessions, "
             + "{} rounds of {} transactions each", seed, sessions, rounds, txnsPerSession);
    setUpWorkloadTables();
    execOnPublisher("INSERT INTO ra SELECT g, g % 17, 'b' || (g % 11), g, 0 "
                    + "FROM generate_series(1, " + (RA_KEYS / 2) + ") g");
    syncAndCheck("seed", TABLES);

    List<Session> all = new ArrayList<>();
    for (int s = 0; s < sessions; s++) {
      all.add(new Session(s, seed + s));
    }
    for (int round = 1; round <= rounds; round++) {
      AtomicBoolean roundDone = new AtomicBoolean(false);
      List<Thread> threads = new ArrayList<>();
      for (Session session : all) {
        Thread t = new Thread(() -> session.run(txnsPerSession), "workload-" + session.id);
        threads.add(t);
        t.start();
      }
      Thread side = null;
      AtomicReference<Throwable> sideFailure = new AtomicReference<>();
      if (duringRound != null) {
        side = new Thread(() -> {
          try {
            duringRound.run(roundDone);
          } catch (Throwable t) {
            sideFailure.set(t);
          }
        }, "round-side-task");
        side.start();
      }
      try {
        long deadline = System.currentTimeMillis() + ROUND_TIMEOUT_MS;
        for (Thread t : threads) {
          t.join(Math.max(1, deadline - System.currentTimeMillis()));
          if (t.isAlive()) {
            fail("round " + round + ": session thread " + t.getName() + " did not finish");
          }
        }
      } finally {
        // Also on a timeout, so the side task does not run on into teardown.
        roundDone.set(true);
        if (side != null) {
          side.join(ROUND_TIMEOUT_MS);
        }
      }
      if (side != null) {
        if (side.isAlive()) {
          fail("round " + round + ": the side task did not finish");
        }
        if (sideFailure.get() != null) {
          throw new RuntimeException("round " + round + ": the side task failed",
                                     sideFailure.get());
        }
      }
      for (Session session : all) {
        if (session.failure != null) {
          throw new RuntimeException("round " + round + ": session " + session.id + " failed",
                                     session.failure);
        }
      }
      int committed = 0;
      int rolledBack = 0;
      int conflicts = 0;
      for (Session session : all) {
        committed += session.committed.get();
        rolledBack += session.rolledBack.get();
        conflicts += session.conflicts.get();
      }
      LOG.info("round {} done: {} committed, {} rolled back on purpose, {} lost to conflicts",
               round, committed, rolledBack, conflicts);
      syncAndCheck("round " + round + " (seed " + seed + ")", TABLES);
      checkLedger("round " + round + " (seed " + seed + ")");
    }
  }

  /** Each committed transaction appears in the subscriber's ledger exactly once. */
  protected void checkLedger(String what) throws Exception {
    List<List<String>> dups = fetchRows(subConn,
        "SELECT session, seq, count(*) FROM ledger GROUP BY session, seq HAVING count(*) > 1 "
        + "ORDER BY 1, 2 LIMIT 10");
    if (!dups.isEmpty()) {
      fail(what + ": transactions applied more than once (session, seq, times): " + dups);
    }
    assertEquals(what + ": ledger rows",
                 scalar(pubConn, "SELECT count(*) FROM ledger"),
                 scalar(subConn, "SELECT count(*) FROM ledger"));
  }

  @FunctionalInterface
  protected interface RoundSideTask {
    void run(AtomicBoolean roundDone);
  }

  /** One publisher session and its generator. */
  private class Session {
    final int id;
    final Random rnd;
    int seq = 0;
    volatile Throwable failure;
    final AtomicInteger committed = new AtomicInteger();
    final AtomicInteger rolledBack = new AtomicInteger();
    final AtomicInteger conflicts = new AtomicInteger();

    Session(int id, long seed) {
      this.id = id;
      this.rnd = new Random(seed);
    }

    void run(int txns) {
      try (Connection conn = newPublisherConnection()) {
        if (!pgPublisher) {
          // With yb_enable_read_committed_isolation on, a READ COMMITTED writer here can hang after
          // a deadlock: its write stays in DocDB's wait queue ("Transaction not found ... Getting
          // status for waiter in wait queue") until the round times out.  The publisher's isolation
          // level is not under test; the apply worker keeps the cluster's default.
          try (Statement stmt = conn.createStatement()) {
            stmt.execute("SET default_transaction_isolation = 'repeatable read'");
          }
        }
        conn.setAutoCommit(false);
        for (int i = 0; i < txns; i++) {
          runOneTransaction(conn);
        }
      } catch (Throwable t) {
        failure = t;
      }
    }

    private void runOneTransaction(Connection conn) throws Exception {
      // Drawn whole before any of it runs, so a conflict that cuts the transaction short leaves
      // the generator where a full run would.
      int size = rnd.nextInt(20) == 0 ? 100 + rnd.nextInt(200) : 1 + rnd.nextInt(12);
      boolean abort = rnd.nextInt(10) == 0;
      List<Step> steps = new ArrayList<>();
      int savepoints = 0;
      for (int op = 0; op < size; op++) {
        int r = rnd.nextInt(100);
        if (r < 6) {
          steps.add(plain("SAVEPOINT sp" + (++savepoints)));
        } else if (r < 9 && savepoints > 0) {
          // Rolling back to sp<k> destroys every later savepoint.
          savepoints = 1 + rnd.nextInt(savepoints);
          steps.add(plain("ROLLBACK TO SAVEPOINT sp" + savepoints));
        } else {
          steps.add(nextStatement());
        }
      }
      try (Statement stmt = conn.createStatement()) {
        for (Step step : steps) {
          if (step.guarded) {
            runGuarded(stmt, step.sql);
          } else {
            stmt.execute(step.sql);
          }
        }
        if (abort) {
          conn.rollback();
          rolledBack.incrementAndGet();
          return;
        }
        stmt.execute("INSERT INTO ledger VALUES (" + id + ", " + (seq + 1) + ", " + size + ")");
        conn.commit();
        seq++;
        committed.incrementAndGet();
      } catch (SQLException e) {
        // Another session got there first: a write conflict, a deadlock, a unique or foreign key
        // the other session's commit made us violate, or a read restart found only at COMMIT.  The
        // transaction is lost.  Anything else is a bug in the workload or the server, and fails
        // the test.
        conn.rollback();
        if (!CONFLICT_STATES.contains(e.getSQLState())
            && !e.getMessage().contains(COMMIT_NEEDS_RESTART)) {
          throw e;
        }
        conflicts.incrementAndGet();
      }
    }

    /**
     * One random statement.  Statements that may hit a key another statement of this
     * transaction already took are guarded: they run inside their own savepoint, so that the
     * transaction survives them, as an application's would.
     */
    private Step nextStatement() {
      int id = 1 + rnd.nextInt(RA_KEYS);
      int k1 = 1 + rnd.nextInt(RB_KEYS);
      String k2 = RB_K2[rnd.nextInt(RB_K2.length)];
      int cid = 1 + rnd.nextInt(RC_KEYS);
      int x = rnd.nextInt(1000) - 100;
      switch (rnd.nextInt(22)) {
        case 0:
          return guarded("INSERT INTO ra VALUES (" + id + ", " + x + ", 'b" + (x % 11) + "', "
                         + nullOr(id + 1000) + ", 0)");
        case 1:
          return plain("INSERT INTO ra VALUES (" + id + ", " + x + ", 'u', NULL, 0) "
                       + "ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a, n = ra.n + 1");
        case 2:
        case 3:
          return plain("UPDATE ra SET a = " + x + ", n = n + 1 WHERE id = " + id);
        case 4:
          return plain("UPDATE ra SET b = " + (rnd.nextBoolean() ? "NULL" : "'b" + x + "'")
                       + " WHERE id = " + id);
        case 5:
          return guarded("UPDATE ra SET u = " + nullOr(rnd.nextInt(RA_KEYS * 2)) + " WHERE id = "
                         + id);
        case 6:
          return guarded("UPDATE ra SET id = " + (1 + rnd.nextInt(RA_KEYS)) + " WHERE id = " + id);
        case 7:
          return plain("DELETE FROM ra WHERE id = " + id);
        case 8:
          return plain("UPDATE ra SET n = n + 1, a = a + 1 WHERE id BETWEEN " + id + " AND "
                       + (id + rnd.nextInt(20)));
        case 9:
          return guarded("INSERT INTO rb VALUES (" + k1 + ", '" + k2 + "', " + x + ", "
                         + nullOr("'w" + rnd.nextInt(400) + "'") + ")");
        case 10:
          return plain("INSERT INTO rb VALUES (" + k1 + ", '" + k2 + "', " + x + ", NULL) "
                       + "ON CONFLICT (k1, k2) DO UPDATE SET v = rb.v + EXCLUDED.v");
        case 11:
        case 12:
          return plain("UPDATE rb SET v = " + x + " WHERE k1 = " + k1 + " AND k2 = '" + k2 + "'");
        case 13:
          return guarded("UPDATE rb SET w = " + nullOr("'w" + rnd.nextInt(400) + "'")
                         + " WHERE k1 = " + k1);
        case 14:
          return guarded("UPDATE rb SET k2 = '" + RB_K2[rnd.nextInt(RB_K2.length)] + "' WHERE k1 = "
                         + k1 + " AND k2 = '" + k2 + "'");
        case 15:
          return plain("DELETE FROM rb WHERE k1 = " + k1 + (rnd.nextBoolean() ? "" : " AND k2 = '"
                       + k2 + "'"));
        case 16:
          return guarded("INSERT INTO rc VALUES (" + cid + ", " + id + ", 'p" + x + "')");
        case 17:
          return plain("UPDATE rc SET payload = payload || '.' WHERE id = " + cid);
        case 18:
          return guarded("UPDATE rc SET ra_id = " + id + " WHERE id = " + cid);
        case 19:
          return plain("DELETE FROM rc WHERE id BETWEEN " + cid + " AND " + (cid + 3));
        case 20:
          // Delete and re-insert the same key in one go.
          return guarded("WITH d AS (DELETE FROM ra WHERE id = " + id + " RETURNING id) "
                         + "INSERT INTO ra SELECT " + id + ", " + x + ", 'again', NULL, 0 "
                         + "WHERE EXISTS (SELECT 1 FROM d)");
        default:
          return plain("UPDATE ra SET a = -a WHERE a BETWEEN " + x + " AND " + (x + 5));
      }
    }

    private String nullOr(Object value) {
      return rnd.nextInt(4) == 0 ? "NULL" : String.valueOf(value);
    }

    /** Runs sql in a savepoint; a unique or foreign key violation rolls back only that. */
    private void runGuarded(Statement stmt, String sql) throws SQLException {
      stmt.execute("SAVEPOINT g");
      try {
        stmt.execute(sql);
        stmt.execute("RELEASE SAVEPOINT g");
      } catch (SQLException e) {
        String state = e.getSQLState();
        if (!"23505".equals(state) && !"23503".equals(state)) {
          throw e;
        }
        // ROLLBACK TO keeps the savepoint.
        stmt.execute("ROLLBACK TO SAVEPOINT g");
        stmt.execute("RELEASE SAVEPOINT g");
      }
    }
  }

  /** A statement of a transaction drawn ahead; guarded ones run in their own savepoint. */
  private static class Step {
    final String sql;
    final boolean guarded;

    Step(String sql, boolean guarded) {
      this.sql = sql;
      this.guarded = guarded;
    }
  }

  private static Step plain(String sql) {
    return new Step(sql, false);
  }

  private static Step guarded(String sql) {
    return new Step(sql, true);
  }
}
