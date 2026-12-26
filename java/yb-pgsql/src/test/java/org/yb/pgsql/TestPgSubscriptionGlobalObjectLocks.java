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
  private static final String TXN_DDL_ERROR =
      "logical replication subscriptions require transactional DDL";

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
   * restarts with disable_global_object_locks, which also turns transactional DDL off.  CREATE
   * SUBSCRIPTION is refused then, and so is DDL that changes an existing subscription's table
   * states.  Once the cluster restarts without the flag, that DDL succeeds.
   */
  @Test
  public void testNoSubscriptionWithoutGlobalObjectLocks() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + PUB_DB);
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    try (Connection conn = getConnectionBuilder().withDatabase(PUB_DB).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY)");
      stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t1, t2");
    }
    try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement stmt = conn.createStatement()) {
      // Disabled, so no worker starts yet.  The slot need not exist: the worker checks before it
      // connects.
      stmt.execute(createSubscriptionSql(SUB_NAME, PUB_NAME,
          "connect = false, enabled = false, slot_name = 'unused_slot'"));
      // Connects only to read the publication's tables, giving it a pg_subscription_rel row each.
      stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY)");
      stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY)");
      stmt.execute(createSubscriptionSql("rel_sub", PUB_NAME,
          "enabled = false, create_slot = false, slot_name = NONE, copy_data = false"));
      assertEquals(2, relStateCount(stmt));
    }

    // disable_global_object_locks is NON_RUNTIME; the cluster is recreated for the next class.
    markClusterNeedsRecreation();
    restartWithExtraFlags("--disable_global_object_locks=true\n");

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
      // An exiting worker can still show for a moment, so look for one that stays up, for longer
      // than the launcher takes to start the next one.
      int lastPid = -1;
      long now = System.currentTimeMillis();
      long lastPidSince = now;
      for (long end = now + 15_000; now < end; now = System.currentTimeMillis()) {
        int pid = applyWorkerPid(conn, SUB_NAME);
        if (pid != lastPid) {
          lastPid = pid;
          lastPidSince = now;
        }
        assertTrue("apply worker " + pid + " keeps running",
                   pid == -1 || now - lastPidSince < 5_000);
        Thread.sleep(POLL_INTERVAL_MS);
      }
      assertEquals(0, tablesyncWorkerCount(conn, SUB_NAME));

      // Each would remove one of rel_sub's pg_subscription_rel rows.
      runInvalidQuery(stmt, "DROP TABLE t1", TXN_DDL_ERROR);
      runInvalidQuery(stmt, "DROP SUBSCRIPTION rel_sub", TXN_DDL_ERROR);
      assertEquals(2, relStateCount(stmt));
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }

    restartWithExtraFlags("");
    try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("DROP TABLE t1");
      stmt.execute("DROP SUBSCRIPTION rel_sub");
      assertEquals(0, relStateCount(stmt));
    }
  }

  /**
   * Restarts the cluster with extraFlags appended to the flagfile.  restart() reuses each
   * daemon's command line, which reads that file; it is restored afterwards.
   */
  private void restartWithExtraFlags(String extraFlags) throws Exception {
    Path flagsFile = Paths.get(TestUtils.getFlagsPath());
    byte[] flags = Files.readAllBytes(flagsFile);
    Files.write(flagsFile, (new String(flags, StandardCharsets.UTF_8) + extraFlags)
        .getBytes(StandardCharsets.UTF_8));
    try {
      connection.close();
      miniCluster.restart();
      assertTrue(miniCluster.waitForTabletServers(1));
    } finally {
      Files.write(flagsFile, flags);
    }
    connection = getConnectionBuilder().connect();
  }

  private static int relStateCount(Statement stmt) throws Exception {
    return getSingleRow(stmt, "SELECT count(*) FROM pg_subscription_rel").getLong(0).intValue();
  }
}
