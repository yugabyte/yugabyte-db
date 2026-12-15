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

import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Subscriptions are enabled on the tservers but not on the masters, so the master never creates
 * yb_system.pg_yb_replication_origin_progress.  The apply worker must then refuse to apply rather
 * than keep its origin's progress in memory only, where a restart would apply some transactions
 * twice.  Its own class because master flags are per class.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionProgressTableMissing extends BasePgSubscriptionApplyTest {

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("ysql_yb_enable_pg_subscription", "false");
    return flagMap;
  }

  @Test
  public void testApplyRefusedWithoutProgressTable() throws Exception {
    List<String> errors = collectPgLogLines("cannot persist replication origin progress");
    List<String> hints = collectPgLogLines(
        "Set ysql_yb_enable_pg_subscription on the masters as well as the tservers.");

    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY)");
    // pgoutput refuses a YB table's default replica identity, CHANGE.
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY)");
    createPubSub("t");
    execOnPublisher("INSERT INTO t VALUES (1)");

    waitForLogLine(errors, "the missing progress table error");
    waitForLogLine(hints, "the hint naming ysql_yb_enable_pg_subscription");
    waitForApplyError();
    assertEquals("rows applied without the progress table", "0",
                 scalar(subConn, "SELECT count(*) FROM t"));
  }
}
