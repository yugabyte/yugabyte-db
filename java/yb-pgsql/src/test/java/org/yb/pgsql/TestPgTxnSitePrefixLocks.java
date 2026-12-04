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
import java.sql.SQLException;
import java.sql.Statement;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Future;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBDaemon;

/**
 * Transaction-site cases for ShouldUseFastMode / SkipPrefixLocks: skip_prefix_locks off, and the
 * flag flipped at runtime while a fast-mode READ COMMITTED transaction is open.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSitePrefixLocks extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSitePrefixLocks.class);

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    flags.put("allowed_preview_flags_csv", "skip_prefix_locks");
    flags.put("skip_prefix_locks", "true");
    return flags;
  }

  private void setSkipPrefixLocks(boolean value) throws Exception {
    for (MiniYBDaemon ts : miniCluster.getTabletServers().values()) {
      setServerFlag(ts.getHostAndPort(), "skip_prefix_locks", String.valueOf(value));
    }
  }

  private Connection setupRangeTable() throws Exception {
    Connection c = session();
    exec(c, "CREATE TABLE r (h int, r int, v int, PRIMARY KEY (h, r))",
         "INSERT INTO r VALUES (1, 1, 0), (1, 2, 0), (2, 1, 0)");
    return c;
  }

  @Test
  public void testL10_2PrefixLocksOnSerForUpdateBlocksRcUpdate() throws Exception {
    // case: id=L-10-2  Normal mode (flag off): the writer's weak lock on (h=1) meets the
    // SERIALIZABLE strong lock on the prefix.
    setSkipPrefixLocks(false);
    Connection c = setupRangeTable();
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL SERIALIZABLE");
    rows(a, "SELECT * FROM r WHERE h = 1 ORDER BY r FOR UPDATE");
    Connection b = session();
    exec(b, "BEGIN ISOLATION LEVEL READ COMMITTED");
    Future<Integer> upd = async(() -> {
      try (Statement s = b.createStatement()) {
        return s.executeUpdate("UPDATE r SET v = v + 1 WHERE h = 1 AND r = 2");
      }
    });
    boolean waited = stillRunning(upd, WAIT_PROBE_MS);
    exec(a, "COMMIT");
    Object out = outcome(upd);
    exec(b, "COMMIT");
    LOG.info("TXNSITE L-10-2 waited=" + waited + " b_update=" + describe(out));
    assertTrue("the RC UPDATE of (1,2) waits for the SERIALIZABLE FOR UPDATE", waited);
    assertEquals(1, out);
  }

  @Test
  public void testL10_4PrefixLocksOnSerReadVsRcInsert() throws Exception {
    // case: id=L-10-4  Control for the other mode: the RC INSERT (1,9) waits for the SERIALIZABLE
    // prefix read or one side gets 40001; never a phantom.
    setSkipPrefixLocks(false);
    Connection c = setupRangeTable();
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL SERIALIZABLE");
    List<String> before = rows(a, "SELECT * FROM r WHERE h = 1 ORDER BY r");
    Connection b = session();
    exec(b, "BEGIN ISOLATION LEVEL READ COMMITTED");
    Future<Integer> ins = async(() -> {
      try (Statement s = b.createStatement()) {
        return s.executeUpdate("INSERT INTO r VALUES (1, 9, 0)");
      }
    });
    boolean waited = stillRunning(ins, WAIT_PROBE_MS);
    Object reread;
    try {
      reread = rows(a, "SELECT * FROM r WHERE h = 1 ORDER BY r");
      exec(a, "COMMIT");
    } catch (SQLException e) {
      reread = e;
      exec(a, "ROLLBACK");
    }
    Object out = outcome(ins);
    try {
      exec(b, "COMMIT");
    } catch (SQLException e) {
      exec(b, "ROLLBACK");
    }
    LOG.info("TXNSITE L-10-4 waited=" + waited + " a_reread=" + reread + " b_insert="
             + describe(out));
    boolean someone40001 = "40001".equals(sqlState(out)) || "40001".equals(sqlState(reread));
    assertTrue("the INSERT waits or one side gets 40001", waited || someone40001);
    if (!(reread instanceof SQLException)) {
      assertEquals("no phantom in the SERIALIZABLE transaction", before, reread);
    }
  }

  @Test
  public void testL10_5FlagFlippedWhileFastModeRcOpen() throws Exception {
    // case: id=L-10-5  A SERIALIZABLE transaction started after the flip must see
    // HasFastModeRRRCTransactions and pick the coarse mode, so it still conflicts with the RC
    // write.
    Connection c = setupRangeTable();
    Connection b = session();
    exec(b, "BEGIN ISOLATION LEVEL READ COMMITTED",
         "UPDATE r SET v = v + 1 WHERE h = 1 AND r = 2");
    setSkipPrefixLocks(false);
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL SERIALIZABLE");
    Future<List<String>> read = async(() -> rows(a, "SELECT * FROM r WHERE h = 1 ORDER BY r"));
    boolean waited = stillRunning(read, WAIT_PROBE_MS);
    Object bCommit = null;
    try {
      exec(b, "COMMIT");
    } catch (SQLException e) {
      bCommit = e;
    }
    Object out = outcome(read);
    try {
      exec(a, "COMMIT");
    } catch (SQLException e) {
      exec(a, "ROLLBACK");
    }
    LOG.info("TXNSITE L-10-5 waited=" + waited + " a_read=" + describe(out) + " b_commit="
             + describe(bCommit));
    boolean someone40001 = "40001".equals(sqlState(out)) || "40001".equals(sqlState(bCommit));
    assertTrue("the SERIALIZABLE read and the RC write conflict", waited || someone40001);
  }
}
