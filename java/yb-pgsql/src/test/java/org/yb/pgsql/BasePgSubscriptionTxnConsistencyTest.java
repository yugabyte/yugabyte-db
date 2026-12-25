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
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;

import org.yb.util.BuildTypeUtil;

/**
 * Transaction workloads checked at fences.  Every publication carries a fence table.  sync()
 * commits a fence row and waits for it on the subscriber: the worker applies in commit order, so
 * once the row is there everything committed before it has been applied, and a check made then
 * needs no polling.  A divergence fails at once instead of after a timeout.
 */
public abstract class BasePgSubscriptionTxnConsistencyTest
    extends BasePgSubscriptionConsistencyTest {

  protected static final String FENCE = "zz_fence";

  private int fenceId = 0;

  protected BasePgSubscriptionTxnConsistencyTest(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected BasePgSubscriptionTxnConsistencyTest(boolean pgPublisher, String replicaIdentity,
                                                 String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  // ---------------------------------------------------------------------------
  //  Setup
  // ---------------------------------------------------------------------------

  /**
   * Runs each DDL statement on both sides, gives every table the test's replica identity, and
   * subscribes to them and the fence.
   *
   * @param withOptions the subscription's WITH (...) options
   * @param tables the tables the DDL creates, all published
   * @param ddl CREATE TABLE / CREATE INDEX statements, run in order on both sides
   */
  protected void setUpTables(String withOptions, List<String> tables, String... ddl)
      throws Exception {
    List<String> all = new ArrayList<>(tables);
    all.add(FENCE);
    for (String stmt : ddl) {
      execOnPublisher(stmt);
      exec(subConn, stmt);
    }
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE " + FENCE + " (id INT PRIMARY KEY)");
      for (String table : all) {
        exec(conn, "ALTER TABLE " + table + " REPLICA IDENTITY " + replicaIdentity);
      }
    }
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE " + String.join(", ", all));
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, withOptions));
    waitForTablesReady(all.size());
  }

  /**
   * setUpTables with copy_data off: tables start empty, or are filled on the publisher after this
   * and replicated.
   */
  protected void setUpTables(List<String> tables, String... ddl) throws Exception {
    setUpTables("copy_data = false", tables, ddl);
  }

  // ---------------------------------------------------------------------------
  //  Publisher workload helpers
  // ---------------------------------------------------------------------------

  /** Runs the statements as one transaction on the publisher. */
  protected void pubTxn(String... stmts) throws Exception {
    txn(pubConn, stmts);
  }

  /** Runs the statements as one transaction on conn, rolling back if one fails. */
  protected static void txn(Connection conn, String... stmts) throws Exception {
    boolean autoCommit = conn.getAutoCommit();
    conn.setAutoCommit(false);
    try (Statement stmt = conn.createStatement()) {
      for (String sql : stmts) {
        stmt.execute(sql);
      }
      conn.commit();
    } catch (Exception e) {
      conn.rollback();
      throw e;
    } finally {
      conn.setAutoCommit(autoCommit);
    }
  }

  // ---------------------------------------------------------------------------
  //  Checks
  // ---------------------------------------------------------------------------

  /**
   * Waits until the subscriber has applied everything committed on the publisher so far.  Fails
   * at once if the worker records an apply error meanwhile: it retries the failing transaction
   * forever, so the fence would never arrive.
   */
  protected void sync() throws Exception {
    fenceId++;
    execOnPublisher("INSERT INTO " + FENCE + " VALUES (" + fenceId + ")");
    String fenceQuery = "SELECT count(*) FROM " + FENCE + " WHERE id = " + fenceId;
    String what = "waiting for fence " + fenceId;
    long timeoutMs = BuildTypeUtil.adjustTimeout(TIMEOUT_MS);
    long deadline = System.currentTimeMillis() + timeoutMs;
    while (!"1".equals(scalar(subConn, fenceQuery))) {
      checkNoApplyErrors(what);
      if (System.currentTimeMillis() > deadline) {
        fail(what + ": it did not arrive in " + timeoutMs + " ms");
      }
      Thread.sleep(POLL_INTERVAL_MS);
    }
    checkNoApplyErrors(what);
  }

  /**
   * sync(), then checks every table: the subscriber holds the publisher's rows, its indexes agree
   * with its tables, and the worker has not hit an apply error.
   */
  protected void syncAndCheck(String what, String... tables) throws Exception {
    sync();
    for (String table : tables) {
      checkSameRows(what, table);
    }
    for (String table : tables) {
      checkIndexes(what, table);
    }
    checkNoApplyErrors(what);
  }
}
