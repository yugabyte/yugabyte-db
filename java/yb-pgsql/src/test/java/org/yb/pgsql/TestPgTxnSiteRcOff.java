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
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;

/** Transaction-site cases with yb_enable_read_committed_isolation=false (CFG-1). */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSiteRcOff extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSiteRcOff.class);

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    flags.put("yb_enable_read_committed_isolation", "false");
    return flags;
  }

  @Test
  public void testT6_1ReadCommittedMapsToRepeatableRead() throws Exception {
    // case: id=T-6-1  With the RC flag off pggate gets RR; as RC the second statement would take
    // a new read point and see the other session's commit.
    Connection c = session();
    createKv(c, "t61", false, 1);
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL READ COMMITTED");
    long first = longValue(a, "SELECT v FROM t61 WHERE k = 1");
    exec(c, "UPDATE t61 SET v = 99 WHERE k = 1");
    long second = longValue(a, "SELECT v FROM t61 WHERE k = 1");
    exec(a, "COMMIT");
    LOG.info("TXNSITE T-6-1 first=" + first + " second=" + second);
    assertEquals(10L, first);
    assertEquals("second SELECT returns the old value (RR snapshot)", 10L, second);
  }

  @Test
  public void testT6_2ReadCommittedMapsToRepeatableReadUpdateFails() throws Exception {
    // case: id=T-6-2  Updating a row changed after the snapshot must fail as RR; as RC it would be
    // re-run and silently succeed.
    Connection c = session();
    createKv(c, "t62", false, 1);
    Connection a = session();
    exec(a, "BEGIN ISOLATION LEVEL READ COMMITTED");
    longValue(a, "SELECT v FROM t62 WHERE k = 1");
    exec(c, "UPDATE t62 SET v = 99 WHERE k = 1");
    Object out = null;
    try {
      exec(a, "UPDATE t62 SET v = v + 1 WHERE k = 1");
    } catch (SQLException e) {
      out = e;
    }
    try {
      exec(a, "ROLLBACK");
    } catch (SQLException e) {
      // Ignore.
    }
    long v = longValue(c, "SELECT v FROM t62 WHERE k = 1");
    LOG.info("TXNSITE T-6-2 update=" + describe(out) + " v=" + v);
    assertSqlState("UPDATE of a row changed after the snapshot", "40001", out);
    assertEquals(99L, v);
  }
}
