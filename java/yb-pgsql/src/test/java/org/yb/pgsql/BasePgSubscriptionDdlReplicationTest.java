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

import java.util.Map;

import org.junit.Before;

/**
 * Helpers for the tests of yb_subscription_replicate_ddl: a publisher database whose DDL is
 * captured into yb_xcluster_ddl_replication.ddl_queue, and a subscriber database that replays it.
 *
 * Both are databases of one cluster, so they share its roles: that a DDL's role must exist on the
 * subscriber is covered by yb.orig.250_ddl_replication.pl, which runs between two clusters.
 */
public abstract class BasePgSubscriptionDdlReplicationTest
    extends BasePgSubscriptionApplyBatchTest {
  protected static final String DDL_QUEUE = "yb_xcluster_ddl_replication.ddl_queue";
  protected static final String REPLICATED_DDLS = "yb_xcluster_ddl_replication.replicated_ddls";

  private int lastMarker = 0;

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("ysql_yb_publish_ddl_queue", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_yb_publish_ddl_queue", "true");
    return flagMap;
  }

  @Before
  public void initDdlReplication() throws Exception {
    exec(pubConn, "CREATE EXTENSION yb_xcluster_ddl_replication");
    exec(subConn, "CREATE EXTENSION yb_xcluster_ddl_replication");
    exec(pubConn, "ALTER DATABASE " + PUB_DB
                  + " SET yb_xcluster_ddl_replication.capture_for_logical_replication = on");
    setReplicateDdl(true);
    // Database settings apply to new sessions.
    pubConn.close();
    subConn.close();
    pubConn = getConnectionBuilder().withDatabase(PUB_DB).connect();
    subConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
    execOnBoth("CREATE TABLE marker (id INT PRIMARY KEY)");
  }

  /** Takes effect when the workers next start. */
  protected void setReplicateDdl(boolean on) throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_subscription_replicate_ddl = "
                  + (on ? "on" : "off"));
  }

  protected void execOnBoth(String sql) throws Exception {
    exec(pubConn, sql);
    exec(subConn, sql);
  }

  /** Subscribes to every table of the publisher, the DDL queue included, and waits for READY. */
  protected void createAllTablesPubSub(String withOptions) throws Exception {
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, withOptions));
    waitForTablesReady(Integer.parseInt(scalar(pubConn,
        "SELECT count(*) FROM pg_publication_tables WHERE pubname = '" + PUB_NAME + "'")));
  }

  /**
   * Waits until everything committed on the publisher so far is applied.  The row this commits
   * for that comes last in the stream, so the caller can then read tables and columns that a DDL
   * before it created.
   */
  protected void waitForCatchup() throws Exception {
    lastMarker++;
    execOnPublisher("INSERT INTO marker VALUES (" + lastMarker + ")");
    waitForSubscriberValue("SELECT count(*) FROM marker WHERE id = " + lastMarker, "1");
  }

  /** The number of DDLs this subscriber has run or was told to skip. */
  protected int replicatedDdlCount() throws Exception {
    return Integer.parseInt(scalar(subConn, "SELECT count(*) FROM " + REPLICATED_DDLS));
  }

  /** Marks the publisher's newest DDL as done on the subscriber, as an operator would. */
  protected void recordNewestDdlAsDone() throws Exception {
    String key = scalar(pubConn, "SELECT ddl_end_time || ', ' || query_id FROM " + DDL_QUEUE
                                 + " ORDER BY ddl_end_time DESC LIMIT 1");
    exec(subConn, "INSERT INTO " + REPLICATED_DDLS + " VALUES (" + key
                  + ", '{\"query\": \"run by hand\"}')");
  }

  protected boolean subscriberHasColumn(String table, String column) throws Exception {
    return scalar(subConn, "SELECT 1 FROM information_schema.columns WHERE table_name = '" + table
                           + "' AND column_name = '" + column + "'") != null;
  }

  protected void waitForDisabled() throws Exception {
    waitForSubscriberValue(
        "SELECT subenabled FROM pg_subscription WHERE subname = '" + SUB_NAME + "'", "f");
  }

  /** Runs statements as one transaction of the publisher. */
  protected void execInTransaction(String... statements) throws Exception {
    pubConn.setAutoCommit(false);
    try {
      for (String sql : statements) {
        exec(pubConn, sql);
      }
      pubConn.commit();
    } finally {
      pubConn.setAutoCommit(true);
    }
  }
}
