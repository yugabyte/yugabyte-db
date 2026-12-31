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

/** Applying an UPDATE to a partitioned subscriber table. */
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

  /**
   * After a DROP COLUMN, a partition's columns can have different attribute
   * numbers than the root's.  The apply worker's set of changed columns uses the
   * root's numbers, so it must be converted for the partition.  Otherwise the
   * UPDATE skips the column without an error, and the old value stays.
   */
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

    // Drop and re-add c in the partition only, so that its attribute number
    // differs from the root's.  The partition must be detached for this.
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

    // Insert the row here too: createPubSub uses copy_data = false.
    exec(subConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1)");
    createPubSub(TABLE);

    // b has the same attribute number in both tables, c does not.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 7, c = 9 WHERE a = 1");

    // b and c are in the same UPDATE, so once b has changed, c must have too.
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "7");

    assertEquals("a replicated UPDATE must apply columns whose attribute "
                 + "number differs between the partition and its root",
                 "9",
                 scalar(subConn, "SELECT c::text FROM " + TABLE + " WHERE a = 1"));

    // Setting c to NULL must also overwrite the old value.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 8, c = NULL WHERE a = 1");
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "8");
    assertEquals("a replicated UPDATE must be able to set such a column to NULL",
                 null,
                 scalar(subConn, "SELECT c::text FROM " + TABLE + " WHERE a = 1"));
  }

  /**
   * An UPDATE of a row that is missing from the partition is reported as a
   * conflict at the default log level, and doesn't insert the row.
   */
  @Test
  public void testUpdateOfMissingRowInPartitionIsReported() throws Exception {
    exec(pubConn, "CREATE TABLE " + TABLE + " (a int PRIMARY KEY, b int)");
    exec(pubConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY " + replicaIdentity);
    exec(subConn, "CREATE TABLE " + TABLE
                  + " (a int NOT NULL, b int, PRIMARY KEY (a)) PARTITION BY LIST (a)");
    exec(subConn, "CREATE TABLE " + LEAF + " PARTITION OF " + TABLE + " DEFAULT");
    List<String> reports = watchLogsFor("conflict=update_missing");
    createPubSub(TABLE);

    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1), (2, 2)");
    waitForRowCount(TABLE, 2);
    exec(subConn, "DELETE FROM " + TABLE + " WHERE a = 2");

    exec(pubConn, "UPDATE " + TABLE + " SET b = 7 WHERE a = 2");
    waitForLogLine(reports, "the missing-row report for a routed UPDATE");
    waitForSubscriberValue("SELECT confl_update_missing FROM pg_stat_subscription_stats "
                           + "WHERE subname = '" + SUB_NAME + "'", "1");

    // Once a later UPDATE is applied, check that the row wasn't inserted.
    exec(pubConn, "UPDATE " + TABLE + " SET b = 8 WHERE a = 1");
    waitForSubscriberValue("SELECT b::text FROM " + TABLE + " WHERE a = 1", "8");
    assertEquals("the routed UPDATE of a missing row must not insert it",
                 "0", scalar(subConn, "SELECT count(*) FROM " + TABLE + " WHERE a = 2"));
  }

  /**
   * An UPDATE of the partition key moves the row to another partition, and the
   * indexes of both partitions must follow.  A DELETE then finds the row there.
   */
  @Test
  public void testUpdateMovesRowToAnotherPartition() throws Exception {
    runForOneReplicaIdentity();
    createPkLessPartitionedTable();
    exec(subConn, "CREATE INDEX ON " + TABLE + " (pk)");
    createPubSub(TABLE);

    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1), (2, 2, 2)");
    waitForRowCount(TABLE, 2);

    exec(pubConn, "UPDATE " + TABLE + " SET k = 11 WHERE pk = 1");
    waitForRows("SELECT tableoid::regclass, pk, id, k FROM " + TABLE,
                Arrays.asList(row(TABLE + "_1", "2", "2", "2"),
                              row(TABLE + "_2", "1", "1", "11")));
    checkIndexes(TABLE + "_1_pk_idx", TABLE + "_2_pk_idx");

    exec(pubConn, "DELETE FROM " + TABLE + " WHERE pk = 1");
    waitForRows("SELECT tableoid::regclass, pk, id, k FROM " + TABLE,
                Arrays.asList(row(TABLE + "_1", "2", "2", "2")));
    checkIndexes(TABLE + "_1_pk_idx", TABLE + "_2_pk_idx");
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /**
   * On the subscriber, partitions by k with a primary key on id, under a root
   * without one.  The publisher's table is not partitioned.
   */
  private void createPkLessPartitionedTable() throws Exception {
    exec(pubConn, "CREATE TABLE " + TABLE + " (pk int PRIMARY KEY, id int, k int)");
    exec(pubConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE " + TABLE + " (pk int, id int, k int) "
                  + "PARTITION BY RANGE (k)");
    exec(subConn, "ALTER TABLE " + TABLE + " REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE " + TABLE + "_1 PARTITION OF " + TABLE
                  + " (PRIMARY KEY (id)) FOR VALUES FROM (0) TO (10)");
    exec(subConn, "CREATE TABLE " + TABLE + "_2 PARTITION OF " + TABLE
                  + " (PRIMARY KEY (id)) FOR VALUES FROM (10) TO (20)");
  }

  /**
   * The root has no primary key, but its partitions do.  An UPDATE can then
   * change the partition's primary key, or move the row to another partition,
   * and both are applied as a delete and an insert.  If the row is missing, the
   * UPDATE must be reported as update_missing and not insert the row, as on PG.
   */
  @Test
  public void testKeyChangeOfMissingRowUnderPkLessRoot() throws Exception {
    runForOneReplicaIdentity();
    createPkLessPartitionedTable();
    createPubSub(TABLE);

    exec(pubConn, "INSERT INTO " + TABLE + " VALUES (1, 1, 1), (2, 2, 2)");
    waitForRowCount(TABLE, 2);
    exec(subConn, "DELETE FROM " + TABLE);

    // Change the partition's primary key.
    exec(pubConn, "UPDATE " + TABLE + " SET id = 11 WHERE pk = 1");
    // Change the partition key column, which moves the row.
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
