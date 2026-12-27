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

import static org.yb.AssertionWrappers.assertTrue;

import java.sql.Connection;
import java.util.List;
import java.util.Map;

import org.yb.client.TestUtils;

/**
 * Helpers for the apply batching tests (yb_subscription_apply_buffer_writes and the
 * yb_subscription_apply_batch_* GUCs).
 *
 * A batch only holds remote transactions the worker has already received, so each test builds a
 * backlog first, in one of two ways:
 *  - disable the subscription, commit on the publisher, enable it again.  The new worker starts
 *    with a batch limit of one and doubles it with each local commit.
 *  - hold the worker inside a remote transaction with the gate (holdGate), commit on the
 *    publisher, release it.  warmUp first, so the limit has grown past one.
 *
 * A subscriber table made by createBatchTable has an extra applied_at column that defaults to
 * now(), the local transaction's start, so count(DISTINCT applied_at) counts the local
 * transactions its rows were applied in.
 */
public abstract class BasePgSubscriptionApplyBatchTest extends BasePgSubscriptionApplyTest {
  /** The advisory lock the gate trigger waits on. */
  protected static final int GATE_LOCK_KEY = 4243;

  private int warmUpIds = 0;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // The default (100ms) would close a batch while the gate holds it.
    appendToYsqlPgConf(flagMap, "yb_subscription_apply_batch_max_delay_ms=10000");
    return flagMap;
  }

  // ---------------------------------------------------------------------------
  //  Tables
  // ---------------------------------------------------------------------------

  /**
   * table (id INT PRIMARY KEY, val TEXT) on both sides, REPLICA IDENTITY DEFAULT, with applied_at
   * on the subscriber only.  Not added to a publication.
   */
  protected void createBatchTable(String table) throws Exception {
    exec(pubConn, "CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT, "
                  + "applied_at TIMESTAMPTZ DEFAULT now())");
    exec(pubConn, "ALTER TABLE " + table + " REPLICA IDENTITY DEFAULT");
    exec(subConn, "ALTER TABLE " + table + " REPLICA IDENTITY DEFAULT");
  }

  /** The local transactions the rows of table matching where were applied in. */
  protected int localTxnCount(String table, String where) throws Exception {
    return Integer.parseInt(scalar(subConn, "SELECT count(DISTINCT applied_at) FROM " + table
                                            + " WHERE " + where));
  }

  /** Commits one INSERT INTO table (id, val) per id, each its own transaction. */
  protected void insertEach(String table, int fromId, int toId) throws Exception {
    for (int id = fromId; id <= toId; id++) {
      execOnPublisher("INSERT INTO " + table + " (id, val) VALUES (" + id + ", 'v" + id + "')");
    }
  }

  /**
   * Applies a backlog of 20 single-row transactions to a table with a deferred check, and returns
   * the number of local transactions they were applied in.  YB has no CREATE CONSTRAINT TRIGGER,
   * so the deferred check is a DEFERRABLE INITIALLY DEFERRED foreign key, from a subscriber-only
   * column, whose RI triggers are enabled ALWAYS so that apply fires them.
   */
  protected int applyBacklogWithDeferredTrigger() throws Exception {
    exec(pubConn, "CREATE TABLE d (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE d REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE TABLE dp (id INT PRIMARY KEY)");
    exec(subConn, "INSERT INTO dp VALUES (1)");
    exec(subConn, "CREATE TABLE d (id INT PRIMARY KEY, val TEXT, "
                  + "applied_at TIMESTAMPTZ DEFAULT now(), "
                  + "p INT DEFAULT 1 REFERENCES dp (id) DEFERRABLE INITIALLY DEFERRED)");
    exec(subConn, "ALTER TABLE d REPLICA IDENTITY DEFAULT");
    List<List<String>> riTriggers = fetchRows(subConn,
        "SELECT tgname FROM pg_trigger WHERE tgrelid = 'd'::regclass AND tgisinternal");
    assertTrue("d has RI triggers", !riTriggers.isEmpty());
    for (List<String> trigger : riTriggers) {
      exec(subConn, "ALTER TABLE d ENABLE ALWAYS TRIGGER \"" + trigger.get(0) + "\"");
    }
    createPubSub("d");

    disableSubscription();
    insertEach("d", 1, 20);
    enableSubscription();

    waitForRowCount("d", 20);
    return localTxnCount("d", "true");
  }

  // ---------------------------------------------------------------------------
  //  The gate
  // ---------------------------------------------------------------------------

  /**
   * gate (id INT PRIMARY KEY) on both sides, for the publication.  On the subscriber, an insert
   * into it with a positive id first reads gate itself, which takes the batch's read point if the
   * batch has not read yet, and then waits for GATE_LOCK_KEY: holdGate keeps the worker inside its
   * local transaction there.  Negative ids pass straight through (warmUp).  ENABLE ALWAYS, since
   * the worker runs as session_replication_role = replica; and qualified names, since it runs with
   * an empty search_path.
   */
  protected void createGate() throws Exception {
    exec(pubConn, "CREATE TABLE gate (id INT PRIMARY KEY)");
    exec(pubConn, "ALTER TABLE gate REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE TABLE gate (id INT PRIMARY KEY)");
    createGateTrigger();
  }

  /** The subscriber's trigger of createGate, for a gate table that exists. */
  protected void createGateTrigger() throws Exception {
    exec(subConn, "CREATE FUNCTION gate_wait() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN IF NEW.id > 0 THEN "
                  + "PERFORM count(*) FROM public.gate; "
                  + "PERFORM pg_advisory_xact_lock(" + GATE_LOCK_KEY + "); "
                  + "END IF; RETURN NULL; END $$");
    exec(subConn, "CREATE TRIGGER gate_wait AFTER INSERT ON gate "
                  + "FOR EACH ROW EXECUTE FUNCTION gate_wait()");
    exec(subConn, "ALTER TABLE gate ENABLE ALWAYS TRIGGER gate_wait");
  }

  /**
   * Applies n remote transactions one at a time, so that the worker's batch limit has doubled past
   * one before a test holds the gate.  The worker's first transaction is applied unbuffered and
   * each local commit after it doubles the limit.
   */
  protected void warmUp(int n) throws Exception {
    for (int i = 0; i < n; i++) {
      warmUpIds++;
      execOnPublisher("INSERT INTO gate VALUES (" + (-warmUpIds) + ")");
      waitForSubscriberValue("SELECT count(*) FROM gate WHERE id = " + (-warmUpIds), "1");
    }
  }

  /**
   * Takes GATE_LOCK_KEY on a new subscriber session and commits gate row id on the publisher.  The
   * caller commits what is to queue behind it, waits with waitForGateHeld, and closes the returned
   * connection to release the gate.
   */
  protected Connection holdGate(int id) throws Exception {
    Connection lockConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
    exec(lockConn, "SELECT pg_advisory_lock(" + GATE_LOCK_KEY + ")");
    execOnPublisher("INSERT INTO gate VALUES (" + id + ")");
    return lockConn;
  }

  /** Waits until the worker waits at the gate, with its local transaction open. */
  protected void waitForGateHeld() throws Exception {
    waitForSubscriberValue(
        "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted", "1");
  }

  // ---------------------------------------------------------------------------
  //  Backlogs
  // ---------------------------------------------------------------------------

  /** Disables the subscription and waits until no node runs its apply worker. */
  protected void disableSubscription() throws Exception {
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    TestUtils.waitFor(() -> {
      int nodes = miniCluster.getPostgresContactPoints().size();
      for (int i = 0; i < nodes; i++) {
        try (Connection conn =
                 getConnectionBuilder().withTServer(i).withDatabase(SUB_DB).connect()) {
          if (workerAlive(conn, SUB_NAME)) {
            return false;
          }
        }
      }
      return true;
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  protected void enableSubscription() throws Exception {
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
  }
}
