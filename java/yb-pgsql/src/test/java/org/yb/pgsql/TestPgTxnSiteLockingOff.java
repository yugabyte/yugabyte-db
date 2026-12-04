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

import static org.yb.AssertionWrappers.*;

import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Future;

import org.junit.Ignore;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;

/**
 * Transaction-site cases with object locking off (legacy DDL mode: no transactional DDL, no
 * table locks), so LockAcquire returns at once and correctness falls back to schema versions.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSiteLockingOff extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSiteLockingOff.class);

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    toggleDDLMode(flags, /* useLegacy */ true);
    // With locking off the grammar rejects LOCK TABLE modes other than ACCESS SHARE; W-20-4 needs
    // the statement to reach LockAcquire, where it is a no-op.
    flags.put("ysql_suppress_unsupported_error", "true");
    return flags;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flags = super.getMasterFlags();
    toggleDDLMode(flags, /* useLegacy */ true);
    return flags;
  }

  private static long columnCount(Connection c, String table, String column)
      throws SQLException {
    return longValue(c, "SELECT count(*) FROM pg_attribute WHERE attrelid = '" + table
        + "'::regclass AND attname = '" + column + "' AND NOT attisdropped");
  }

  // known-failure: category=gh issue=#36935 family=T (read time)
  @Ignore
  @Test
  public void testT17_2LegacyCatalogReadUsesTransactionSnapshot() throws Exception {
    // case: id=T-17-2  With object locking off, catalog reads use kLegacyCatalog and their own
    // read time; a user query on pg_class in RR must still use the transaction snapshot.
    Connection c = session();
    createKv(c, "t172", false, 1);
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL REPEATABLE READ");
    longValue(a, "SELECT v FROM t172 WHERE k = 1");
    exec(c, "CREATE TABLE newt (k int)");
    long n = longValue(a, "SELECT count(*) FROM pg_class WHERE relname = 'newt'");
    exec(a, "COMMIT");
    LOG.info("TXNSITE T-17-2 newt_in_pg_class=" + n);
    // TODO(#36935 similar): YSQL user queries on catalogs see DDL committed after the snapshot.
    assertEquals("same query returns 0 (PG17)", 0L, n);
  }

  @Test
  public void testL21_5DdlAgainstOpenDml() throws Exception {
    // case: id=L-21-5  LockAcquire is a no-op with locking off; the DML must fail with a
    // schema-version error or succeed on one schema, never write wrong data (DEV-10).
    Connection c = session();
    createKv(c, "l215", false, 1, 2);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE l215 SET v = v + 1 WHERE k = 1");
    Connection a = session();
    Future<Boolean> alter = async(() -> {
      exec(a, "ALTER TABLE l215 ADD COLUMN c3 int DEFAULT 5");
      return true;
    });
    boolean alterWaited = stillRunning(alter, WAIT_PROBE_MS);
    Object bOut = null;
    try {
      exec(b, "UPDATE l215 SET v = v + 1 WHERE k = 2", "COMMIT");
    } catch (SQLException e) {
      bOut = e;
      try {
        exec(b, "ROLLBACK");
      } catch (SQLException e2) {
        // Ignore.
      }
    }
    Object alterOut = outcome(alter);
    boolean hasC3 = columnCount(c, "l215", "c3") == 1;
    List<String> rows = rows(c, hasC3 ? "SELECT k, v, c3 FROM l215 ORDER BY k"
                                      : "SELECT k, v FROM l215 ORDER BY k");
    LOG.info("TXNSITE L-21-5 alter_waited=" + alterWaited + " alter=" + describe(alterOut)
             + " dml=" + describe(bOut) + " rows=" + rows);
    String c3 = hasC3 ? ",5" : "";
    List<String> expected = bOut == null
        ? Arrays.asList("1,11" + c3, "2,21" + c3)
        : Arrays.asList("1,10" + c3, "2,20" + c3);
    assertEquals("the DML applies fully or not at all, on one schema", expected, rows);
  }

  @Test
  public void testR9_3ParameterizedPortalSchemaMismatch() throws Exception {
    // case: id=R-9-3  can_retry is false for named or parameterized portals; a schema mismatch
    // must reach the client as an error with no wrong rows written.
    Connection c = session();
    createKv(c, "r93", false, 1);
    Connection a = session();
    Object out;
    try (PreparedStatement ps = a.prepareStatement("UPDATE r93 SET v = v + ? WHERE k = ?")) {
      ps.setInt(1, 1);
      ps.setInt(2, 1);
      assertEquals(1, ps.executeUpdate());
      exec(c, "ALTER TABLE r93 ADD COLUMN extra int");
      try {
        out = ps.executeUpdate();
      } catch (SQLException e) {
        out = e;
      }
    }
    long v = longValue(c, "SELECT v FROM r93 WHERE k = 1");
    LOG.info("TXNSITE R-9-3 second_execute=" + describe(out) + " v=" + v
             + (out instanceof SQLException ? "" : " (not-staged: no schema mismatch reached)"));
    if (out instanceof SQLException) {
      assertEquals("an error writes nothing", 11L, v);
    } else {
      assertEquals(1, out);
      assertEquals("one execution applies exactly once", 12L, v);
    }
  }

  @Test
  public void testW11_2SerializableReadsOwnWriteInFunction() throws Exception {
    // case: id=W-11-2  Legacy catalog mode under SERIALIZABLE skips snapshot management, so the
    // flush at snapshot reset is skipped; read-your-writes then relies on the read-path flush.
    Connection c = session();
    exec(c, "CREATE TABLE w112 (k int PRIMARY KEY, v int)",
         "CREATE FUNCTION f112() RETURNS bigint LANGUAGE plpgsql AS $$ BEGIN "
             + "INSERT INTO w112 VALUES (1, 1); "
             + "RETURN (SELECT count(*) FROM w112 WHERE k = 1); END $$");
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL SERIALIZABLE");
    long n = longValue(a, "SELECT f112()");
    exec(a, "COMMIT");
    LOG.info("TXNSITE W-11-2 seen=" + n);
    assertEquals("the SELECT sees the row the INSERT just wrote", 1L, n);
  }

  @Test
  public void testW20_4ObjectLockNoOpWithLockingOff() throws Exception {
    // case: id=W-20-4  Documents DEV-10 with buffered writes: LOCK TABLE does not wait, the other
    // session's insert of the same key waits on our row, and there is no 40P01.
    Connection c = session();
    exec(c, "CREATE TABLE w204t (k int PRIMARY KEY, v int)",
         "CREATE TABLE w204u (k int PRIMARY KEY)",
         "CREATE FUNCTION f204() RETURNS text LANGUAGE plpgsql AS $$ BEGIN "
             + "INSERT INTO w204u VALUES (1); "
             + "LOCK TABLE w204t IN ACCESS EXCLUSIVE MODE; RETURN 'done'; END $$");
    Connection b = session();
    exec(b, "BEGIN", "LOCK TABLE w204t IN ACCESS EXCLUSIVE MODE");
    Connection a = session();
    exec(a, "BEGIN");
    Future<String> f = async(() -> stringValue(a, "SELECT f204()"));
    boolean lockWaited = stillRunning(f, WAIT_PROBE_MS);
    Future<Integer> ins = async(() -> {
      try (Statement s = b.createStatement()) {
        return s.executeUpdate("INSERT INTO w204u VALUES (1)");
      }
    });
    boolean insWaited = stillRunning(ins, WAIT_PROBE_MS);
    Object fOut = lockWaited ? null : outcome(f);
    Object aCommit = null;
    if (!lockWaited) {
      try {
        exec(a, "COMMIT");
      } catch (SQLException e) {
        aCommit = e;
      }
    }
    Object insOut = outcome(ins);
    if (lockWaited) {
      fOut = outcome(f);
    }
    LOG.info("TXNSITE W-20-4 lock_waited=" + lockWaited + " f=" + describe(fOut)
             + " b_insert_waited=" + insWaited + " b_insert=" + describe(insOut)
             + " a_commit=" + describe(aCommit));
    assertFalse("LOCK TABLE does not wait with object locking off", lockWaited);
    assertEquals("done", fOut);
    assertTrue("the other insert waits on our row", insWaited);
    assertNull(aCommit);
    assertSqlState("the other insert after we commit", "23505", insOut);
  }

  // known-failure: category=owner issue=none family=G (retry gates)
  @Ignore
  @Test
  public void testG8_2DdlInRcBlockWithLockingOff() throws Exception {
    // case: id=G-8-2  YBIsCurrentStmtDdl blocks the RC retry because DDL has no savepoint
    // rollback: 40001 at the DDL, and ROLLBACK leaves no trace of it.
    Connection c = session();
    createKv(c, "g82", false, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE g82 SET v = v + 10 WHERE k = 1");
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL READ COMMITTED", "SELECT 1");
    Future<Boolean> ddl = async(() -> {
      exec(a, "ALTER TABLE g82 ADD COLUMN extra int");
      return true;
    });
    boolean ddlWaited = stillRunning(ddl, WAIT_PROBE_MS);
    Object bCommit = null;
    try {
      exec(b, "COMMIT");
    } catch (SQLException e) {
      bCommit = e;
    }
    Object out = outcome(ddl);
    try {
      exec(a, "ROLLBACK");
    } catch (SQLException e) {
      // Ignore.
    }
    long extra = columnCount(c, "g82", "extra");
    LOG.info("TXNSITE G-8-2 ddl_waited=" + ddlWaited + " b_commit=" + describe(bCommit)
             + " ddl=" + describe(out)
             + " extra_after_rollback=" + extra);
    // TODO(owner to decide): with locking off the ALTER neither waits nor fails, aborts the
    // other RC transaction instead, and survives ROLLBACK (legacy DDL is not transactional).
    assertSqlState("DDL in an RC block with locking off", "40001", out);
    assertEquals("ROLLBACK leaves no trace of the DDL", 0L, extra);
  }
}
