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
import static org.yb.AssertionWrappers.assertTrue;
import java.sql.Connection;
import java.sql.Statement;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;

/**
 * Tests of apply behavior other than plain DML: conflicts, missing rows,
 * privileges, triggers and origin progress.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionApplyChecks extends BasePgSubscriptionApplyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionApplyChecks.class);

  public TestPgSubscriptionApplyChecks(String replicaIdentity) {
    super(replicaIdentity);
  }

  /** yb_disable_transactional_writes set for the database must not affect the worker. */
  @Test
  public void testDisableTransactionalWritesIsIgnored() throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_disable_transactional_writes = on");
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val INT)");
    });
    exec(pubConn, "INSERT INTO t VALUES (1, 1), (2, 2)");
    exec(pubConn, "UPDATE t SET val = 10 WHERE id = 1");
    exec(pubConn, "DELETE FROM t WHERE id = 2");
    exec(pubConn, "INSERT INTO t VALUES (3, 3)");
    waitForRows("SELECT id, val FROM t ORDER BY id",
                Arrays.asList(row("1", "10"), row("3", "3")));
  }

  /**
   * A replicated INSERT that collides with a diverged local row reports the
   * duplicate key, as on PG, rather than overwriting the row, and leaves the
   * indexes consistent.  TestPgSubscriptionSkipTransaction has the same conflict
   * on a table without secondary indexes.
   */
  @Test
  public void testConflictingInsertOnIndexedTableIsReported() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT, tag TEXT)");
      stmt.execute("CREATE INDEX idx_val ON t (val)");
      stmt.execute("CREATE UNIQUE INDEX idx_tag ON t (tag)");
    });

    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("INSERT INTO t VALUES (1, 'local', 'local_tag')");
    }

    List<String> errors = watchLogsFor("duplicate key value violates unique constraint \"t_pkey\"");
    execOnPublisher("INSERT INTO t VALUES (1, 'from_pub', 'pub_tag')");

    // The apply worker cannot get past the duplicate key, so it retries and
    // records the failure rather than silently replacing the row.
    waitForLogLine(errors, "the duplicate key error");
    waitForApplyError();

    assertEquals(Arrays.asList(row("1", "local", "local_tag")),
                 fetchRows(subConn, "SELECT id, val, tag FROM t"));

    checkIndexes("idx_val", "idx_tag");
  }

  /**
   * Finding the local row is a read, so it needs SELECT on the table.  Only
   * UPDATE is granted here, so a permission error can only come from the read.
   */
  @Test
  public void testApplyRequiresSelectPrivilegeOnTarget() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    });

    execOnPublisher("INSERT INTO t VALUES (1, 'seed')");
    waitForRows("SELECT id, val FROM t", Arrays.asList(row("1", "seed")));

    // A subscription can only be owned by a superuser, so grant it, hand over
    // the subscription, and take it away again - the worker then applies as an
    // unprivileged role.  The worker is stopped meanwhile, so the new one
    // starts with all of this in place.
    exec(subConn, "ALTER SUBSCRIPTION test_sub DISABLE");
    TestUtils.waitFor(() -> !workerAlive(subConn, SUB_NAME), TIMEOUT_MS, POLL_INTERVAL_MS);
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("CREATE ROLE sub_owner SUPERUSER LOGIN");
      // A non-superuser owner's connection needs a password unless the
      // superuser waives it, and apply runs as the table owner unless
      // run_as_owner is set (PG16+); both would fail before the privilege check.
      stmt.execute("ALTER SUBSCRIPTION test_sub SET (password_required = false, "
                   + "run_as_owner = true)");
      stmt.execute("ALTER SUBSCRIPTION test_sub OWNER TO sub_owner");
      stmt.execute("ALTER ROLE sub_owner NOSUPERUSER");
      stmt.execute("GRANT UPDATE ON t TO sub_owner");
    }
    List<String> errors = watchLogsFor("permission denied for table t$");
    exec(subConn, "ALTER SUBSCRIPTION test_sub ENABLE");

    execOnPublisher("UPDATE t SET val = 'must_not_apply' WHERE id = 1");

    // The apply must fail rather than proceed; the worker retries, so the error
    // count keeps climbing while the row stays put.
    waitForLogLine(errors, "the permission error");
    waitForApplyError();

    assertEquals(Arrays.asList(row("1", "seed")),
                 fetchRows(subConn, "SELECT id, val FROM t"));
  }

  /**
   * A trigger that fires only on INSERT fires for replicated inserts, and not
   * for the UPDATE or DELETE applied to the same rows, which still read the row
   * as every replicated UPDATE and DELETE does.
   */
  @Test
  public void testApplyOnTableWithInsertOnlyTrigger() throws Exception {
    runForOneReplicaIdentity();
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      exec(conn, "CREATE TABLE t_audit (id INT, val TEXT)");
      // Schema-qualified: the apply worker runs with an empty search_path, so an
      // unqualified name in the trigger body would not resolve.
      exec(conn, "CREATE FUNCTION t_audit_fn() RETURNS TRIGGER AS $$ "
                 + "BEGIN INSERT INTO public.t_audit VALUES (NEW.id, NEW.val); "
                 + "RETURN NEW; END; $$ LANGUAGE plpgsql");
      exec(conn, "CREATE TRIGGER t_ins AFTER INSERT ON t "
                 + "FOR EACH ROW EXECUTE FUNCTION t_audit_fn()");
      // Replicated writes only fire triggers on a subscriber that enables them.
      exec(conn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_ins");
      exec(conn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
      createReadControl(conn);
    }
    createPubSub("t", READ_CONTROL);
    keepSessionOffIndexes();

    execOnPublisher("INSERT INTO t VALUES (1, 'a'), (2, 'b')");
    waitForRows("SELECT id, val FROM t ORDER BY id",
                Arrays.asList(row("1", "a"), row("2", "b")));
    syncOnReadControl("before");
    long scans = pkeyScans("t");

    execOnPublisher("UPDATE t SET val = 'a2' WHERE id = 1");
    execOnPublisher("DELETE FROM t WHERE id = 2");
    syncOnReadControl("after");
    waitForRows("SELECT id, val FROM t ORDER BY id", Arrays.asList(row("1", "a2")));

    long reads = pkeyScans("t") - scans;
    assertTrue("the UPDATE and the DELETE must each read the row; the primary key "
               + "was scanned " + reads + " times", reads >= 2);
    // The INSERT trigger fired for the two inserts, and for nothing else.
    assertEquals(Arrays.asList(row("1", "a"), row("2", "b")),
                 fetchRows(subConn, "SELECT id, val FROM t_audit ORDER BY id"));
  }

  /**
   * Row triggers on DELETE and AFTER UPDATE get the stored row as OLD, not the
   * publisher's.  The subscriber's val differs from the publisher's on purpose,
   * and DEFAULT identity keeps the lookup on the key alone.
   */
  @Test
  public void testDeleteAndUpdateTriggersSeeStoredOldRow() throws Exception {
    runForOneReplicaIdentity();
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      exec(conn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    }
    createPubSub("t");
    execOnPublisher("INSERT INTO t VALUES (1, 'pub1'), (2, 'pub2')");
    waitForRowCount("t", 2);

    exec(subConn, "UPDATE t SET val = 'sub' || id");
    exec(subConn, "CREATE TABLE t_audit (op TEXT, old_val TEXT, new_val TEXT)");
    exec(subConn, "CREATE FUNCTION t_audit_fn() RETURNS TRIGGER AS $$ BEGIN "
                  + "IF TG_OP = 'DELETE' THEN "
                  + "INSERT INTO public.t_audit VALUES ('D', OLD.val, NULL); "
                  + "ELSE INSERT INTO public.t_audit VALUES ('U', OLD.val, NEW.val); "
                  + "END IF; RETURN NULL; END; $$ LANGUAGE plpgsql");
    exec(subConn, "CREATE TRIGGER t_aud AFTER UPDATE OR DELETE ON t "
                  + "FOR EACH ROW EXECUTE FUNCTION t_audit_fn()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_aud");

    execOnPublisher("UPDATE t SET val = 'new1' WHERE id = 1");
    execOnPublisher("DELETE FROM t WHERE id = 2");
    waitForRowCount("t_audit", 2);
    assertEquals(Arrays.asList(row("D", "sub2", null), row("U", "sub1", "new1")),
                 fetchRows(subConn, "SELECT op, old_val, new_val FROM t_audit ORDER BY op"));
  }

  /**
   * An UPDATE or DELETE of a row that is missing on the subscriber is logged
   * and counted as a conflict, as on PG.  The table has only a primary key, so
   * a write could address the row without reading it first.  This checks that
   * the worker still reads it.
   */
  @Test
  public void testUpdateAndDeleteOfMissingRowAreReported() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    });

    List<String> updateReports = watchLogsFor("conflict=update_missing");
    List<String> deleteReports = watchLogsFor("conflict=delete_missing");

    execOnPublisher("INSERT INTO t VALUES (1, 'keep'), (2, 'gone'), (3, 'gone')");
    waitForRowCount("t", 3);

    // Diverge: the rows the publisher is about to change are not here.
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("DELETE FROM t WHERE id IN (2, 3)");
    }

    execOnPublisher("UPDATE t SET val = 'updated' WHERE id = 2");
    execOnPublisher("DELETE FROM t WHERE id = 3");
    waitForLogLine(updateReports, "the missing-row report for UPDATE");
    waitForLogLine(deleteReports, "the missing-row report for DELETE");
    String stats = "SELECT confl_update_missing, confl_delete_missing "
        + "FROM pg_stat_subscription_stats WHERE subname = '" + SUB_NAME + "'";
    waitForRows(stats, Arrays.asList(row("1", "1")));

    // Neither change wrote a row, and the stream keeps flowing.
    execOnPublisher("INSERT INTO t VALUES (4, 'sentinel')");
    waitForRows("SELECT id, val FROM t ORDER BY id",
                Arrays.asList(row("1", "keep"), row("4", "sentinel")));
  }

  /**
   * On YB, the origin progress is advanced in memory at commit.
   * pg_replication_origin_status must show it after each applied transaction.
   */
  @Test
  public void testOriginProgressAdvancesOnApply() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    });

    execOnPublisher("INSERT INTO t VALUES (1, 'a')");
    waitForRowCount("t", 1);
    String first = waitForOriginProgressAbove("0/0");

    execOnPublisher("INSERT INTO t VALUES (2, 'b')");
    waitForRowCount("t", 2);
    waitForOriginProgressAbove(first);

    // PG rejects a skip LSN that is below the origin's progress, as 0/1 is
    // here.  YB skips this check, because each node has its own progress.
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = '0/1')");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = NONE)");
  }

  /**
   * On YB, a node's origin progress in memory can be left over from a dropped
   * origin that had the same ID.  A new worker must not start from it: here it
   * is ahead of the publisher, so the worker would never receive the new row.
   */
  @Test
  public void testWorkerIgnoresOldOriginProgress() throws Exception {
    runForOneReplicaIdentity();
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    });
    execOnPublisher("INSERT INTO t VALUES (1, 'a')");
    waitForRowCount("t", 1);

    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    TestUtils.waitFor(() -> !workerAlive(subConn, SUB_NAME), TIMEOUT_MS, POLL_INTERVAL_MS);
    exec(subConn, "SELECT pg_replication_origin_advance('pg_' || oid, '70000000/0') "
                  + "FROM pg_subscription WHERE subname = '" + SUB_NAME + "'");
    // The advance also saved the progress.  A dropped origin has no saved progress.
    try (Connection conn = getConnectionBuilder().withDatabase("yb_system").connect()) {
      exec(conn, "DELETE FROM pg_yb_replication_origin_progress");
    }
    assertEquals("the progress in memory", "70000000/00000000",
                 scalar(subConn, "SELECT pg_replication_origin_progress('pg_' || oid, false) "
                                 + "FROM pg_subscription WHERE subname = '" + SUB_NAME + "'"));
    execOnPublisher("INSERT INTO t VALUES (2, 'b')");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    waitForRowCount("t", 2);
  }

  /**
   * A table that the tests update on the publisher to make the worker flush its
   * stats (see syncOnReadControl).  The tables these tests count reads on use
   * REPLICA IDENTITY DEFAULT, so each read is a primary key lookup, which
   * idx_scan of the primary key counts.
   */
  private static final String READ_CONTROL = "read_ctl";

  private static void createReadControl(Connection conn) throws Exception {
    exec(conn, "CREATE TABLE " + READ_CONTROL + " (id INT PRIMARY KEY, val TEXT)");
    exec(conn, "ALTER TABLE " + READ_CONTROL + " REPLICA IDENTITY DEFAULT");
  }

  /** Keeps this session's own reads off the indexes, so only the worker counts. */
  private void keepSessionOffIndexes() throws Exception {
    exec(subConn, "SET enable_indexscan = off");
    exec(subConn, "SET enable_indexonlyscan = off");
    exec(subConn, "SET enable_bitmapscan = off");
  }

  /** Lookups of table's rows through its primary key on the subscriber. */
  private long pkeyScans(String table) throws Exception {
    return Long.parseLong(scalar(subConn, "SELECT idx_scan FROM pg_stat_user_indexes "
                                          + "WHERE indexrelname = '" + table + "_pkey'"));
  }

  /**
   * Replicates an UPDATE of the read control and waits for its primary key
   * lookup to be counted.  The worker flushes all its stats together, so the
   * counts of every change replicated before it are final then.  It also checks
   * that idx_scan counts the worker's primary key lookups at all.
   */
  private void syncOnReadControl(String when) throws Exception {
    if ("0".equals(scalar(subConn, "SELECT count(*) FROM " + READ_CONTROL))) {
      execOnPublisher("INSERT INTO " + READ_CONTROL + " VALUES (1, 'x')");
      waitForRowCount(READ_CONTROL, 1);
    }
    long before = pkeyScans(READ_CONTROL);
    execOnPublisher("UPDATE " + READ_CONTROL + " SET val = '" + when + "' WHERE id = 1");
    LOG.info("Waiting for the read control's UPDATE ({}) to be looked up", when);
    TestUtils.waitFor(() -> pkeyScans(READ_CONTROL) > before, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** Waits until the subscription's origin reports a remote_lsn above lsn. */
  private String waitForOriginProgressAbove(String lsn) throws Exception {
    String query = "SELECT s.remote_lsn FROM pg_replication_origin_status s "
        + "JOIN pg_subscription sub ON s.external_id = 'pg_' || sub.oid "
        + "WHERE sub.subname = 'test_sub' AND s.remote_lsn > '" + lsn + "'";
    TestUtils.waitFor(() -> !fetchRows(subConn, query).isEmpty(),
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    return fetchRows(subConn, query).get(0).get(0);
  }
}
