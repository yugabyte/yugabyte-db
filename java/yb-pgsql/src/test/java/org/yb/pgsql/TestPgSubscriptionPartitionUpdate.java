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

import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;

/**
 * Applying an UPDATE to a partitioned subscriber table whose partition does not
 * share the root's attribute numbers.
 *
 * A partition that has had a column dropped keeps a gap in its attribute
 * numbers, so its live columns sit at higher numbers than the root's.  The
 * apply worker builds the set of columns to write against the root, and the
 * partition it routes the row to has no range table entry of its own, so that
 * set has to be translated before it can be used against the partition.  When
 * it is not, YBCExecuteUpdate leaves the untranslated columns out of the write
 * and they silently keep their old values - no error, just stale data on the
 * subscriber.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionPartitionUpdate
    extends BasePgSubscriptionApplyTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionPartitionUpdate.class);

  private static final String TABLE = "parttest";
  private static final String LEAF = TABLE + "_1";

  public TestPgSubscriptionPartitionUpdate(String replicaIdentity) {
    super(replicaIdentity);
  }

  /** Live columns of relation, as "name=attnum" ordered by attnum. */
  private String attnums(String relation) throws Exception {
    return scalar(subConn,
                  "SELECT string_agg(attname || '=' || attnum, ',' "
                  + "ORDER BY attnum) FROM pg_attribute "
                  + "WHERE attrelid = '" + relation + "'::regclass "
                  + "AND attnum > 0 AND NOT attisdropped");
  }

  @Test
  public void testUpdateIntoPartitionWithDroppedColumn() throws Exception {
    exec(pubConn, "CREATE TABLE " + TABLE + " (a int PRIMARY KEY, b int, c int)");
    exec(pubConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY " + replicaIdentity);
    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1)");

    exec(subConn, "CREATE TABLE " + TABLE
                  + " (a int NOT NULL, b int, c int, PRIMARY KEY (a)) "
                  + "PARTITION BY LIST (a)");
    exec(subConn, "CREATE TABLE " + LEAF + " PARTITION OF " + TABLE
                  + " DEFAULT");

    // Push the partition's c past the root's highest attribute number, while
    // leaving the visible column order identical to the root's.  Detaching
    // first is what allows the partition alone to be altered.
    exec(subConn, "ALTER TABLE " + TABLE + " DETACH PARTITION " + LEAF);
    exec(subConn, "ALTER TABLE " + LEAF + " DROP COLUMN c");
    exec(subConn, "ALTER TABLE " + LEAF + " ADD COLUMN c int");
    exec(subConn, "ALTER TABLE " + TABLE + " ATTACH PARTITION " + LEAF
                  + " DEFAULT");

    String rootAttnums = attnums(TABLE);
    String leafAttnums = attnums(LEAF);
    LOG.info("root attnums: {}", rootAttnums);
    LOG.info("leaf attnums: {}", leafAttnums);
    assertEquals("the root should be unaffected by the partition's DDL",
                 "a=1,b=2,c=3", rootAttnums);
    assertEquals("this test is only meaningful while the partition's c sits "
                 + "past the root's highest attribute number",
                 "a=1,b=2,c=4", leafAttnums);

    // Seed the row the UPDATE will target instead of copying it: copy_data
    // leaves the table in tablesync state 's' against a YB publisher, and DML
    // arriving in that state is skipped as already covered by the copy, so the
    // UPDATE under test would never be applied.
    exec(subConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1)");
    createPubSub(TABLE);

    // One UPDATE touching a column on either side of the root's last attribute
    // number: b lands at the same number in both, c does not.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 7, c = 9 WHERE a = 1");

    // b and c travel in the same UPDATE, so once b has arrived the write that
    // carried c has been applied too - waiting on b and then asserting c fails
    // fast with the actual value instead of timing out.
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "7");

    assertEquals("a replicated UPDATE must apply columns whose attribute "
                 + "number differs between the partition and its root",
                 "9",
                 scalar(subConn, "SELECT c::text FROM " + TABLE + " WHERE a = 1"));

    // Setting a column to NULL is the same write path, and the case
    // 013_partition covers: the new value has to overwrite, not be skipped.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 8, c = NULL WHERE a = 1");
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "8");
    assertEquals("a replicated UPDATE must be able to set such a column to NULL",
                 null,
                 scalar(subConn, "SELECT c::text FROM " + TABLE + " WHERE a = 1"));
  }

  /**
   * A routed UPDATE of a row missing from the partition: the write-only path
   * learns of it from the rows-affected count, and has to report it as the
   * not-found branch does, at the default log level.
   */
  @Test
  public void testUpdateOfMissingRowInPartitionIsReported() throws Exception {
    exec(pubConn, "CREATE TABLE " + TABLE + " (a int PRIMARY KEY, b int)");
    exec(pubConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY " + replicaIdentity);
    exec(subConn, "CREATE TABLE " + TABLE
                  + " (a int NOT NULL, b int, PRIMARY KEY (a)) PARTITION BY LIST (a)");
    exec(subConn, "CREATE TABLE " + LEAF + " PARTITION OF " + TABLE + " DEFAULT");
    List<String> reports = collectPgLogLines("conflict=update_missing");
    createPubSub(TABLE);

    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1), (2, 2)");
    waitForRowCount(TABLE, 2);
    exec(subConn, "DELETE FROM " + TABLE + " WHERE a = 2");

    exec(pubConn, "UPDATE " + TABLE + " SET b = 7 WHERE a = 2");
    waitForLogLine(reports, "the missing-row report for a routed UPDATE");
    waitForSubscriberValue("SELECT confl_update_missing FROM pg_stat_subscription_stats "
                           + "WHERE subname = '" + SUB_NAME + "'", "1");

    // The UPDATE was a no-op: it must not have inserted the row.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 8 WHERE a = 1");
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "8");
    assertEquals("the routed UPDATE of a missing row must not insert it",
                 "0", scalar(subConn, "SELECT count(*) FROM " + TABLE + " WHERE a = 2"));
  }

  /**
   * A partitioned root without a primary key whose partitions have their own:
   * the root's key can't see a change of the partition's key, so an UPDATE
   * that changes it, or that moves the row to another partition, must read the
   * row.  Written blind, a row missing here would be re-created by the insert
   * half of the change, where PG skips it and reports update_missing.
   */
  @Test
  public void testKeyChangeOfMissingRowUnderPkLessRoot() throws Exception {
    exec(pubConn, "CREATE TABLE " + TABLE + " (pk int PRIMARY KEY, id int, k int)");
    exec(pubConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE " + TABLE + " (pk int, id int, k int) "
                  + "PARTITION BY RANGE (k)");
    exec(subConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE " + TABLE + "_1 PARTITION OF " + TABLE
                  + " (PRIMARY KEY (id)) FOR VALUES FROM (0) TO (10)");
    exec(subConn, "CREATE TABLE " + TABLE + "_2 PARTITION OF " + TABLE
                  + " (PRIMARY KEY (id)) FOR VALUES FROM (10) TO (20)");
    createPubSub(TABLE);

    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1), (2, 2, 2)");
    waitForRowCount(TABLE, 2);
    exec(subConn, "DELETE FROM " + TABLE);

    // A change of the partition's key, within the partition.
    exec(pubConn, "UPDATE " + TABLE + " SET id = 11 WHERE pk = 1");
    // A change of the partition key, which moves the row.
    exec(pubConn, "UPDATE " + TABLE + " SET k = 12 WHERE pk = 2");
    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (3, 3, 3)");
    waitForRows("SELECT pk FROM " + TABLE + " WHERE pk = 3", Arrays.asList(row("3")));

    assertEquals("an UPDATE of a missing row must not re-create it",
                 Arrays.asList(row("3")),
                 fetchRows(subConn, "SELECT pk FROM " + TABLE + " ORDER BY pk"));
    waitForSubscriberValue("SELECT confl_update_missing FROM pg_stat_subscription_stats "
                           + "WHERE subname = '" + SUB_NAME + "'", "2");
  }
}
