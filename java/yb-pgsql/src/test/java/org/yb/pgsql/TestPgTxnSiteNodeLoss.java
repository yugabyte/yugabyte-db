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

import com.google.common.net.HostAndPort;

import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBDaemon;

/** Transaction-site cases that kill a tserver of a three-node RF3 cluster. */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSiteNodeLoss extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSiteNodeLoss.class);

  @Override
  protected int getInitialNumTServers() {
    return 3;
  }

  @Override
  protected int getReplicationFactor() {
    return 3;
  }

  @Test
  public void testC1_5MinorityReplicaLossAfterCommit() throws Exception {
    // case: id=C-1-5  Once COMMIT has returned, losing one replica of three must not lose any
    // committed row (TXN-3).
    Connection c = session();
    exec(c, "CREATE TABLE c15 (k int, v int, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS",
         "BEGIN",
         "INSERT INTO c15 SELECT g, g FROM generate_series(1, 100) g",
         "COMMIT",
         "INSERT INTO c15 SELECT g, g FROM generate_series(101, 200) g");

    String victimIp = getPgHost(2);
    HostAndPort victim = null;
    for (MiniYBDaemon ts : miniCluster.getTabletServers().values()) {
      if (ts.getLocalhostIP().equals(victimIp)) {
        victim = ts.getHostAndPort();
      }
    }
    assertNotNull("tserver behind postgres endpoint 2", victim);
    miniCluster.killTabletServerOnHostPort(victim);

    List<String> attempts = new ArrayList<>();
    String result = null;
    long deadline = System.currentTimeMillis() + 120000;
    while (result == null && System.currentTimeMillis() < deadline) {
      try (Connection r = getConnectionBuilder().withTServer(0).connect()) {
        result = stringValue(r, "SELECT count(*) || ',' || sum(v) FROM c15");
      } catch (SQLException e) {
        attempts.add(e.getSQLState());
        Thread.sleep(1000);
      }
    }
    LOG.info("TXNSITE C-1-5 result=" + result + " failed_attempts=" + attempts);
    assertEquals("all committed rows readable after one tserver of three is killed",
                 "200,20100", result);
  }
}
