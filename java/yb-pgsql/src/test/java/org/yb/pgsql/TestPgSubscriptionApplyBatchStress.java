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
import java.util.Random;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Same-row ordering across the remote transactions of a batch on a three-node subscriber.  A
 * batch sends its writes when pggate's buffer fills, without waiting, and only at its commit
 * waits for them all; a second write to a row still in flight must wait for the first.  Many
 * small transactions on a few hot keys, applied in batches, must leave exactly the publisher's
 * rows.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBatchStress extends BasePgSubscriptionApplyBatchTest {
  private static final int NUM_NODES = 3;
  private static final int HOT_KEYS = 10;
  private static final int TXNS = 1000;
  private static final long CONVERGE_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(600000);

  @Override
  protected int getInitialNumTServers() {
    return NUM_NODES;
  }

  @Override
  protected int getReplicationFactor() {
    return NUM_NODES;
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 1200;
  }

  @Test
  public void testHotKeysConverge() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE h (id INT PRIMARY KEY, n INT, tag TEXT)");
      // Makes UPDATEs and DELETEs read their local rows, through the batched lookups.
      exec(conn, "CREATE INDEX h_tag ON h (tag)");
      exec(conn, "ALTER TABLE h REPLICA IDENTITY DEFAULT");
    }
    createPubSub("h");
    execOnPublisher("INSERT INTO h SELECT g, 0, 't0' FROM generate_series(1, " + HOT_KEYS + ") g");
    waitForRowCount("h", HOT_KEYS);

    // Half as a backlog, which batches up to the limit; half while the worker keeps up.
    disableSubscription();
    Random rnd = new Random(42);
    int nextId = 1000;
    for (int i = 0; i < TXNS; i++) {
      if (i == TXNS / 2) {
        enableSubscription();
      }
      int key = 1 + rnd.nextInt(HOT_KEYS);
      switch (rnd.nextInt(10)) {
        case 0:
          execOnPublisher("INSERT INTO h VALUES (" + (nextId++) + ", " + i + ", 'i" + i + "')");
          break;
        case 1:
          execOnPublisher("DELETE FROM h WHERE id = (SELECT max(id) FROM h WHERE id >= 1000)");
          break;
        case 2:
          execOnPublisher("BEGIN; UPDATE h SET n = n + 1, tag = 't" + i + "' WHERE id = " + key
                          + "; UPDATE h SET n = n + 1 WHERE id = " + (key % HOT_KEYS + 1)
                          + "; COMMIT");
          break;
        default:
          execOnPublisher("UPDATE h SET n = n + 1, tag = 't" + i + "' WHERE id = " + key);
          break;
      }
    }

    String query = "SELECT id, n, tag FROM h ORDER BY id";
    TestUtils.waitFor(() -> fetchRows(pubConn, query).equals(fetchRows(subConn, query)),
                      CONVERGE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the subscriber holds the publisher's rows",
                 fetchRows(pubConn, query), fetchRows(subConn, query));
  }
}
