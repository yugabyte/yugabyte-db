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

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.sql.Connection;
import java.sql.Statement;
import java.util.concurrent.atomic.AtomicBoolean;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;

/**
 * Subscriptions require cluster-wide object locking: with disable_global_object_locks set, object
 * locking is on locally only, and subscription DDL run on another node would go unseen.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionGlobalObjectLocks extends BasePgSubscriptionLifecycleTest {
  private static final String DETAIL = "disable_global_object_locks is set";

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  /**
   * A subscription created with global object locks on gets no apply worker once the cluster
   * restarts with disable_global_object_locks, and CREATE SUBSCRIPTION is refused.
   */
  @Test
  public void testNoSubscriptionWithoutGlobalObjectLocks() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement stmt = conn.createStatement()) {
      // Disabled, so no worker starts yet.  The slot need not exist: the worker checks before it
      // connects.
      stmt.execute(createSubscriptionSql(SUB_NAME, PUB_NAME,
          "connect = false, enabled = false, slot_name = 'unused_slot'"));
    }

    // disable_global_object_locks is NON_RUNTIME.  restart() reuses each daemon's command line,
    // which reads this flagfile; the cluster is recreated for the next class.
    markClusterNeedsRecreation();
    Path flagsFile = Paths.get(TestUtils.getFlagsPath());
    byte[] flags = Files.readAllBytes(flagsFile);
    Files.write(flagsFile, (new String(flags, StandardCharsets.UTF_8)
        + "--disable_global_object_locks=true\n").getBytes(StandardCharsets.UTF_8));
    try {
      connection.close();
      miniCluster.restart();
      assertTrue(miniCluster.waitForTabletServers(1));
    } finally {
      Files.write(flagsFile, flags);
    }
    connection = getConnectionBuilder().connect();

    AtomicBoolean warned = new AtomicBoolean();
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      tserver.getLogPrinter().addErrorListener(new LogErrorListener() {
        @Override
        public void handleLine(String line) {
          if (line.contains("logical replication apply worker for subscription \"" + SUB_NAME
                            + "\" is not started")) {
            warned.set(true);
          }
        }

        @Override
        public void reportErrorsAtEnd() {}
      });
    }

    try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement stmt = conn.createStatement()) {
      // The detail is part of the message pgjdbc reports.
      runInvalidQuery(stmt, createSubscriptionSql("refused_sub", PUB_NAME, "connect = false"),
                      true /* matchAll */, "CREATE SUBSCRIPTION is unavailable", DETAIL);

      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
      // The launcher starts a worker every wal_retrieve_retry_interval (5s), and each exits at
      // once with the WARNING.
      TestUtils.waitFor(warned::get, 60_000, POLL_INTERVAL_MS);
      int first = applyWorkerPid(conn, SUB_NAME);
      Thread.sleep(3000);
      int pid = applyWorkerPid(conn, SUB_NAME);
      assertTrue("no apply worker may keep running; pid " + pid, pid == -1 || pid != first);
      assertEquals(0, tablesyncWorkerCount(conn, SUB_NAME));
    }
  }
}
