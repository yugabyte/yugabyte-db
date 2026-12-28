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

import java.sql.Connection;
import java.util.Map;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/** Old entries leave the DDL queue and replicated_ddls, on both sides. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationCleanup extends BasePgSubscriptionDdlReplicationTest {
  /** A key put in by hand for a DDL that has not arrived. */
  private static final String BY_HAND = "7";

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("xcluster_cleanup_tables_frequency_secs", "5");
    return flagMap;
  }

  private String queryIds(Connection conn, String table) throws Exception {
    return scalar(conn, "SELECT string_agg(CASE WHEN query_id < 10 THEN query_id::text "
                        + "ELSE 'new' END, ',' ORDER BY ddl_end_time) FROM " + table);
  }

  private void skipByHand() throws Exception {
    exec(subConn, "INSERT INTO " + REPLICATED_DDLS + " VALUES (3, " + BY_HAND + ", '{}')");
  }

  @Test
  public void testDeleteReachesTheSubscriber() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");
    skipByHand();
    execOnPublisher("ALTER TABLE t ADD COLUMN a INT");
    waitForCatchup();
    assertEquals("queue", "new", queryIds(subConn, DDL_QUEUE));
    assertEquals("replicated_ddls", BY_HAND + ",new", queryIds(subConn, REPLICATED_DDLS));

    execOnPublisher("DELETE FROM " + DDL_QUEUE);
    execOnPublisher("INSERT INTO t VALUES (1, 1)");
    waitForCatchup();
    assertEquals("queue", null, queryIds(subConn, DDL_QUEUE));
    assertEquals("replicated_ddls", BY_HAND, queryIds(subConn, REPLICATED_DDLS));
    assertEquals("rows", "1", scalar(subConn, "SELECT a FROM t"));
  }

  @Test
  public void testMasterDeletesOldEntries() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");
    skipByHand();
    disableSubscription();
    // An entry from 1970 that the subscriber has nothing to do for.
    execOnPublisher("INSERT INTO " + DDL_QUEUE + " VALUES (1, 5, '{\"version\": 1, "
                    + "\"query\": \"ANALYZE t\", \"command_tag\": \"ANALYZE\"}')");
    execOnPublisher("INSERT INTO " + REPLICATED_DDLS + " VALUES (1, 5, '{}')");
    execOnPublisher("ALTER TABLE t ADD COLUMN a INT");
    String old = " WHERE query_id = 5";
    TestUtils.waitFor(
        () -> "0".equals(scalar(pubConn, "SELECT count(*) FROM " + DDL_QUEUE + old)),
        TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("old keys", "0",
                 scalar(pubConn, "SELECT count(*) FROM " + REPLICATED_DDLS + old));
    String newDdl = " WHERE yb_data->>'query' LIKE 'ALTER TABLE%'";
    assertEquals("new entry", "1", scalar(pubConn, "SELECT count(*) FROM " + DDL_QUEUE + newDdl));
    assertEquals("new key", "1",
                 scalar(pubConn, "SELECT count(*) FROM " + REPLICATED_DDLS + newDdl));

    // The slot was behind the cleanup.
    enableSubscription();
    execOnPublisher("INSERT INTO t VALUES (1, 1)");
    waitForCatchup();
    assertEquals("queue", "new", queryIds(subConn, DDL_QUEUE));
    assertEquals("replicated_ddls", BY_HAND + ",new", queryIds(subConn, REPLICATED_DDLS));
    assertEquals("rows", "1", scalar(subConn, "SELECT a FROM t"));
  }
}
