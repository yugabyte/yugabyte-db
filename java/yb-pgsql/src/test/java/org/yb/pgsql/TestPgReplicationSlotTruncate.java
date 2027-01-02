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

import com.google.common.net.HostAndPort;
import com.yugabyte.PGConnection;
import com.yugabyte.replication.LogSequenceNumber;
import com.yugabyte.replication.PGReplicationConnection;
import com.yugabyte.replication.PGReplicationStream;
import com.yugabyte.replication.fluent.logical.ChainedLogicalStreamBuilder;
import java.nio.ByteBuffer;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.PgOutputMessageDecoder.*;

/** TRUNCATE in logical replication, as pgoutput sends it. */
@RunWith(value = YBTestRunner.class)
public class TestPgReplicationSlotTruncate extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgReplicationSlotTruncate.class);

  private static final String SLOT = "test_slot";
  private static final long READ_TIMEOUT_MS = 90_000;
  private static final String HASH_RANGE_FLAG =
      "ysql_yb_enable_consistent_replication_from_hash_range";

  // The tests of combinations run hundreds of DDLs.
  @Override
  public int getTestMethodTimeoutSec() {
    return 2400;
  }

  @Override
  protected int getInitialNumTServers() {
    return PgReplicationSlotTestUtil.NUM_TSERVERS;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    PgReplicationSlotTestUtil.addCommonTServerFlags(flagMap);
    toggleDDLMode(flagMap, /* useLegacy */ false);
    flagMap.put("ysql_yb_enable_ddl_savepoint_support", "true");
    // pgoutput does not support the replica identity CHANGE.
    flagMap.put("ysql_yb_default_replica_identity", "DEFAULT");
    flagMap.put("allowed_preview_flags_csv", HASH_RANGE_FLAG);
    flagMap.put(HASH_RANGE_FLAG, "true");
    flagMap.put("vmodule", "cdcsdk_virtual_wal=4");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    PgReplicationSlotTestUtil.addCommonMasterFlags(flagMap);
    toggleDDLMode(flagMap, /* useLegacy */ false);
    flagMap.put("ysql_yb_enable_ddl_savepoint_support", "true");
    // Lets testUnsafeTruncate truncate tables of a slot.
    flagMap.put("enable_truncate_cdcsdk_table", "true");
    return flagMap;
  }

  @Before
  public void waitForListenNotifyBootstrapBeforeTest() throws Exception {
    waitForListenNotifyBootstrap();
  }

  // Null for a NULL column.
  private static String textValue(PgOutputMessageTupleColumn column) {
    return column instanceof PgOutputMessageTupleColumnValue
        ? ((PgOutputMessageTupleColumnValue) column).textValue : null;
  }

  private void execute(String... statements) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      for (String statement : statements) {
        stmt.execute(statement);
      }
    }
  }

  /**
   * Reads a slot, and describes what it sends as strings such as "INSERT t1(1, a)". RELATION
   * messages are left out: they only give the names.
   */
  private class SlotReader implements AutoCloseable {
    private final Connection conn;
    private final PGReplicationStream stream;
    private final Map<Integer, String> tableNames = new HashMap<>();
    /** What readUntilDone returns. */
    private final List<String> descriptions = new ArrayList<>();

    SlotReader(String slotName, String publications, String... options) throws Exception {
      conn = getConnectionBuilder().withTServer(0).replicationConnect();
      ChainedLogicalStreamBuilder builder = conn.unwrap(PGConnection.class)
          .getReplicationAPI()
          .replicationStream()
          .logical()
          .withSlotName(slotName)
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .withSlotOption("proto_version", 1)
          .withSlotOption("publication_names", publications);
      for (int i = 0; i < options.length; i += 2) {
        builder = builder.withSlotOption(options[i], options[i + 1]);
      }
      stream = builder.start();
    }

    /** Reads up to the transaction that inserts into the table "done", which is left out. */
    List<PgOutputMessage> readMessagesUntilDone() throws Exception {
      List<PgOutputMessage> result = new ArrayList<>();
      descriptions.clear();
      int transactionStart = 0;
      int descriptionsStart = 0;
      boolean done = false;
      final long deadlineMs = System.currentTimeMillis() + READ_TIMEOUT_MS;
      while (true) {
        ByteBuffer buffer = stream.readPending();
        if (buffer == null) {
          if (System.currentTimeMillis() > deadlineMs) {
            throw new AssertionError("The slot did not send everything, only: " + result);
          }
          Thread.sleep(10);
          continue;
        }
        PgOutputMessage message = PgOutputMessageDecoder.DecodeBytes(buffer);
        LOG.info("Received {}", message);
        if (message instanceof PgOutputRelationMessage) {
          PgOutputRelationMessage relation = (PgOutputRelationMessage) message;
          assertEquals("Replica identity of " + relation.name, 'd', relation.replicaIdentity);
          tableNames.put(relation.oid, relation.name);
        } else if (message instanceof PgOutputBeginMessage) {
          transactionStart = result.size();
          descriptionsStart = descriptions.size();
        } else if (message instanceof PgOutputInsertMessage) {
          done = done || "done".equals(tableNames.get(((PgOutputInsertMessage) message).oid));
        } else if (message instanceof PgOutputCommitMessage && done) {
          stream.setAppliedLSN(stream.getLastReceiveLSN());
          stream.setFlushedLSN(stream.getLastReceiveLSN());
          descriptions.subList(descriptionsStart, descriptions.size()).clear();
          return new ArrayList<>(result.subList(0, transactionStart));
        }
        result.add(message);
        if (!(message instanceof PgOutputRelationMessage)) {
          // Not later, when a table could have another name.
          descriptions.add(describe(message));
        }
      }
    }

    List<String> readUntilDone() throws Exception {
      readMessagesUntilDone();
      return new ArrayList<>(descriptions);
    }

    private String describe(PgOutputMessage message) {
      if (message instanceof PgOutputBeginMessage) {
        return "BEGIN";
      }
      if (message instanceof PgOutputCommitMessage) {
        return "COMMIT";
      }
      if (message instanceof PgOutputInsertMessage) {
        PgOutputInsertMessage insert = (PgOutputInsertMessage) message;
        return "INSERT " + tableNames.get(insert.oid) + describe(insert.tuple);
      }
      if (message instanceof PgOutputUpdateMessage) {
        PgOutputUpdateMessage update = (PgOutputUpdateMessage) message;
        return "UPDATE " + tableNames.get(update.oid) + describe(update.new_tuple);
      }
      if (message instanceof PgOutputDeleteMessage) {
        PgOutputDeleteMessage delete = (PgOutputDeleteMessage) message;
        return "DELETE " + tableNames.get(delete.oid) + describe(delete.oldTuple);
      }
      if (message instanceof PgOutputTruncateMessage) {
        PgOutputTruncateMessage truncate = (PgOutputTruncateMessage) message;
        // Every table must have been described before, or a subscriber could not find it.
        return "TRUNCATE " + truncate.oids.stream()
            .map(oid -> String.valueOf(tableNames.get(oid)))
            .sorted()
            .collect(Collectors.joining(", "))
            + (truncate.cascade ? " CASCADE" : "")
            + (truncate.restartIdentity ? " RESTART IDENTITY" : "");
      }
      return message.toString();
    }

    private String describe(PgOutputMessageTuple tuple) {
      return tuple.columns.stream()
          .map(column -> String.valueOf(textValue(column)))
          .collect(Collectors.joining(", ", "(", ")"));
    }

    @Override
    public void close() throws Exception {
      stream.close();
      conn.close();
    }
  }

  private void createSlot(String name) throws Exception {
    try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
      PGReplicationConnection replConnection =
          conn.unwrap(PGConnection.class).getReplicationAPI();
      PgReplicationSlotTestUtil.createSlot(replConnection, name, "pgoutput");
    }
  }

  /** Creates the slot, runs the statements and checks what the slot sends for them. */
  private void assertStreamed(List<String> expected, String... statements) throws Exception {
    createSlot(SLOT);
    execute(statements);
    assertSlotSends(expected);
  }

  private void assertSlotSends(List<String> expected) throws Exception {
    execute("INSERT INTO done VALUES (1)");
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      assertEquals(expected, reader.readUntilDone());
    }
  }

  @Before
  public void createDoneTable() throws Exception {
    execute("CREATE TABLE done (a int PRIMARY KEY)");
  }

  @Test
  public void testOrderWithRows() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY, b text)",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    assertStreamed(
        Arrays.asList(
            "BEGIN", "INSERT t1(1, a)", "COMMIT",
            "BEGIN", "TRUNCATE t1", "COMMIT",
            "BEGIN",
            "INSERT t1(2, b)", "INSERT t2(1)", "TRUNCATE t1", "INSERT t1(2, c)", "INSERT t2(2)",
            "TRUNCATE t1", "INSERT t1(2, d)",
            "COMMIT",
            "BEGIN", "TRUNCATE t1, t2", "COMMIT",
            "BEGIN", "INSERT t1(3, e)", "COMMIT"),
        "INSERT INTO t1 VALUES (1, 'a')",
        "TRUNCATE t1",
        "BEGIN",
        "INSERT INTO t1 VALUES (2, 'b')",
        "INSERT INTO t2 VALUES (1)",
        "TRUNCATE t1",
        "INSERT INTO t1 VALUES (2, 'c')",
        "INSERT INTO t2 VALUES (2)",
        "TRUNCATE t1",
        "INSERT INTO t1 VALUES (2, 'd')",
        "COMMIT",
        "TRUNCATE t1, t2",
        "INSERT INTO t1 VALUES (3, 'e')");
  }

  @Test
  public void testCascadeAndRestartIdentity() throws Exception {
    execute(
        "CREATE TABLE parent (a serial PRIMARY KEY)",
        "CREATE TABLE child (a int PRIMARY KEY REFERENCES parent)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    assertStreamed(
        Arrays.asList(
            "BEGIN", "TRUNCATE child, parent CASCADE", "COMMIT",
            "BEGIN", "TRUNCATE child, parent RESTART IDENTITY", "COMMIT",
            "BEGIN", "TRUNCATE child, parent CASCADE RESTART IDENTITY", "COMMIT"),
        "TRUNCATE parent CASCADE",
        "TRUNCATE parent, child RESTART IDENTITY",
        "TRUNCATE parent RESTART IDENTITY CASCADE");
  }

  // The rows that an AFTER TRUNCATE trigger inserts must survive on the subscriber.
  @Test
  public void testRowsInsertedByTriggers() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE FUNCTION insert_row() RETURNS trigger LANGUAGE plpgsql AS "
            + "$$ BEGIN INSERT INTO t1 VALUES (TG_ARGV[0]::int); RETURN NULL; END $$",
        "CREATE TRIGGER before_truncate BEFORE TRUNCATE ON t1 EXECUTE FUNCTION insert_row(1)",
        "CREATE TRIGGER after_truncate AFTER TRUNCATE ON t1 EXECUTE FUNCTION insert_row(2)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    assertStreamed(
        Arrays.asList("BEGIN", "INSERT t1(1)", "TRUNCATE t1", "INSERT t1(2)", "COMMIT"),
        "TRUNCATE t1");
  }

  @Test
  public void testWithOtherDdlInTransaction() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    assertStreamed(
        Arrays.asList(
            "BEGIN", "INSERT t1(1)", "INSERT t1(2, x)", "TRUNCATE t1", "INSERT t1(3, y)",
            "INSERT t1(4)", "COMMIT"),
        "BEGIN",
        "INSERT INTO t1 VALUES (1)",
        "ALTER TABLE t1 ADD COLUMN b text",
        "INSERT INTO t1 VALUES (2, 'x')",
        "TRUNCATE t1",
        "INSERT INTO t1 VALUES (3, 'y')",
        "ALTER TABLE t1 DROP COLUMN b",
        "INSERT INTO t1 VALUES (4)",
        "COMMIT");
  }

  private void createPartitionedTable() throws Exception {
    execute(
        "CREATE TABLE root (a int PRIMARY KEY) PARTITION BY RANGE (a)",
        "CREATE TABLE leaf1 PARTITION OF root FOR VALUES FROM (0) TO (10)",
        "CREATE TABLE leaf2 PARTITION OF root FOR VALUES FROM (10) TO (20)");
  }

  @Test
  public void testPartitionedTablePublishedAsLeaves() throws Exception {
    createPartitionedTable();
    execute("CREATE PUBLICATION pub FOR TABLE root, done");
    assertStreamed(
        Arrays.asList(
            "BEGIN", "INSERT leaf1(1)", "TRUNCATE leaf1, leaf2", "INSERT leaf2(11)", "COMMIT",
            "BEGIN", "TRUNCATE leaf2", "COMMIT"),
        "BEGIN",
        "INSERT INTO root VALUES (1)",
        "TRUNCATE root",
        "INSERT INTO root VALUES (11)",
        "COMMIT",
        "TRUNCATE leaf2");
  }

  @Test
  public void testPartitionedTablePublishedAsRoot() throws Exception {
    createPartitionedTable();
    execute("CREATE PUBLICATION pub FOR TABLE root, done WITH (publish_via_partition_root)");
    // As in PostgreSQL, a TRUNCATE of a single leaf can't be sent as one of the root. No rows here:
    // those of the partitions are not streamed for such a publication yet (#22503).
    assertStreamed(
        Arrays.asList("BEGIN", "TRUNCATE root", "COMMIT", "BEGIN", "TRUNCATE root", "COMMIT"),
        "TRUNCATE root",
        "TRUNCATE leaf2",
        "BEGIN",
        "TRUNCATE leaf1",
        "TRUNCATE root",
        "COMMIT");
  }

  @Test
  public void testOnlyPublishedTruncates() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE TABLE unpublished (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR TABLE t1, done",
        "CREATE PUBLICATION pub_insert FOR TABLE t2 WITH (publish = 'insert')");
    createSlot(SLOT);
    execute(
        "TRUNCATE unpublished",
        "INSERT INTO t2 VALUES (1)",
        "TRUNCATE t2",
        "TRUNCATE t1, t2, unpublished",
        "INSERT INTO done VALUES (1)");
    try (SlotReader reader = new SlotReader(SLOT, "pub,pub_insert")) {
      assertEquals(
          Arrays.asList(
              "BEGIN", "INSERT t2(1)", "COMMIT",
              "BEGIN", "TRUNCATE t1", "COMMIT"),
          reader.readUntilDone());
    }
  }

  // The client has nothing to acknowledge for a TRUNCATE that is not published, so the walsender
  // must do it. Otherwise the slot keeps history for as long as the published tables are idle.
  @Test
  public void testUnpublishedTruncatesDoNotHoldSlot() throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "cdcsdk_update_restart_time_interval_secs", "0");
    }
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE TABLE unpublished (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR TABLE t1, done WITH (publish = 'insert, update, delete')");
    createSlot(SLOT);
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      for (String truncate : Arrays.asList("TRUNCATE unpublished", "TRUNCATE t1")) {
        execute(truncate, truncate);
        String beforeLast;
        try (Statement stmt = connection.createStatement()) {
          beforeLast = getSingleRow(stmt, "SELECT clock_timestamp()::text").getString(0);
        }
        execute(truncate);
        // The reader does not read here, so it acknowledges nothing.
        waitForRestartTime(beforeLast);
      }
      execute("INSERT INTO t1 VALUES (1)", "INSERT INTO done VALUES (1)");
      assertEquals(Arrays.asList("BEGIN", "INSERT t1(1)", "COMMIT"), reader.readUntilDone());
    }
  }

  private void waitForRestartTime(String time) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      long deadlineMs = System.currentTimeMillis() + 60_000;
      while (!getSingleRow(stmt, String.format(
          "SELECT yb_restart_time > '%s' FROM pg_replication_slots WHERE slot_name = '%s'",
          time, SLOT)).getBoolean(0)) {
        if (System.currentTimeMillis() > deadlineMs) {
          throw new AssertionError("The slot did not move past " + time);
        }
        Thread.sleep(100);
      }
    }
  }

  @Test
  public void testRollback() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    assertStreamed(
        Arrays.asList("BEGIN", "INSERT t1(2)", "INSERT t2(1)", "TRUNCATE t2", "COMMIT"),
        "BEGIN",
        "INSERT INTO t1 VALUES (1)",
        "TRUNCATE t1",
        "ROLLBACK",
        "BEGIN",
        "INSERT INTO t1 VALUES (2)",
        "INSERT INTO t2 VALUES (1)",
        "SAVEPOINT s",
        "TRUNCATE t1",
        "ROLLBACK TO s",
        "TRUNCATE t2",
        "COMMIT");
  }

  @Test
  public void testTableCreatedInTransaction() throws Exception {
    execute("CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    execute(
        "BEGIN",
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "TRUNCATE t1",
        "COMMIT",
        "BEGIN",
        "TRUNCATE t1",
        "DROP TABLE t1",
        "COMMIT");
    assertSlotSends(
        Arrays.asList("BEGIN", "TRUNCATE t1", "COMMIT", "BEGIN", "TRUNCATE t1", "COMMIT"));
  }

  // Without a table rewrite, TRUNCATE deletes the data of the tablets instead of replacing them.
  @Test
  public void testUnsafeTruncate() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES",
        "SET yb_enable_alter_table_rewrite = off");
    assertStreamed(
        Arrays.asList(
            "BEGIN", "TRUNCATE t1, t2", "COMMIT",
            "BEGIN", "INSERT t1(1)", "COMMIT"),
        "TRUNCATE t1, t2",
        "INSERT INTO t1 VALUES (1)");
  }

  @Test
  public void testOtherDatabase() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES",
        "CREATE DATABASE other_db");
    try (Connection conn = getConnectionBuilder().withDatabase("other_db").connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE TABLE t2 (a int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
      createSlot(SLOT);
      stmt.execute("TRUNCATE t2");
    }
    execute("TRUNCATE t1");
    assertSlotSends(Arrays.asList("BEGIN", "TRUNCATE t1", "COMMIT"));
  }

  @Test
  public void testRestartBeforeAcknowledging() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    List<String> expected = Arrays.asList(
        "BEGIN", "INSERT t1(1)", "TRUNCATE t1", "INSERT t1(2)", "COMMIT",
        "BEGIN", "TRUNCATE t1", "COMMIT");
    assertStreamed(
        expected,
        "BEGIN",
        "INSERT INTO t1 VALUES (1)",
        "TRUNCATE t1",
        "INSERT INTO t1 VALUES (2)",
        "COMMIT",
        "TRUNCATE t1");
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      assertEquals(expected, reader.readUntilDone());
    }
  }

  // The walsender writes a transaction above logical_decoding_work_mem to disk and reads it back.
  @Test
  public void testSpilledTransaction() throws Exception {
    final int numRows = 3000;
    execute(
        "ALTER DATABASE yugabyte SET logical_decoding_work_mem = '64kB'",
        "CREATE TABLE t1 (a int, b text, PRIMARY KEY (a ASC))",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    execute(
        "BEGIN",
        "INSERT INTO t1 SELECT i, repeat('x', 100) FROM generate_series(1, " + numRows + ") i",
        "TRUNCATE t1, t2 RESTART IDENTITY",
        "INSERT INTO t1 SELECT i, repeat('y', 100) FROM generate_series(1, " + numRows + ") i",
        "COMMIT",
        "INSERT INTO done VALUES (1)");
    List<String> expected = new ArrayList<>();
    expected.add("BEGIN");
    for (String letter : Arrays.asList("x", "y")) {
      if (letter.equals("y")) {
        expected.add("TRUNCATE t1, t2 RESTART IDENTITY");
      }
      String text = String.join("", Collections.nCopies(100, letter));
      for (int i = 1; i <= numRows; i++) {
        expected.add("INSERT t1(" + i + ", " + text + ")");
      }
    }
    expected.add("COMMIT");
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      assertEquals(expected, reader.readUntilDone());
    }
  }

  @Test
  public void testHashRangeSlots() throws Exception {
    // Such a slot needs a publication of a single table. Every range has a tablet, so it gets some
    // of the 100 rows. TRUNCATE goes back to the default of one tablet per tserver, also 3.
    execute(
        "DROP TABLE done",
        "CREATE TABLE done (a int PRIMARY KEY) SPLIT INTO 3 TABLETS",
        "CREATE PUBLICATION pub FOR TABLE done");
    List<String> ranges = Arrays.asList("0,21845", "21845,43690", "43690,65536");
    for (int i = 0; i < ranges.size(); i++) {
      createSlot(SLOT + i);
    }
    execute(
        "TRUNCATE done",
        "INSERT INTO done SELECT generate_series(1, 100)",
        "TRUNCATE done",
        // A table rewrite. The table is empty, since a rewrite also sends the rows that it copies.
        "ALTER TABLE done ADD COLUMN b float DEFAULT random()",
        "INSERT INTO done SELECT generate_series(1, 100)");
    for (int i = 0; i < ranges.size(); i++) {
      try (SlotReader reader = new SlotReader(SLOT + i, "pub", "hash_range", ranges.get(i))) {
        for (int j = 0; j < 2; j++) {
          List<String> received = reader.readUntilDone();
          received.removeAll(Arrays.asList("BEGIN", "COMMIT"));
          assertEquals(ranges.get(i), Arrays.asList("TRUNCATE done"), received);
        }
      }
    }
  }

  @Test
  public void testDmlKindsAroundTruncate() throws Exception {
    execute(
        // The changes of one statement to different tablets have no fixed order. A range key keeps
        // the table on one tablet, while TRUNCATE does not keep SPLIT INTO.
        "CREATE TABLE t1 (a int, b int, PRIMARY KEY (a ASC))",
        "CREATE TABLE source (a int PRIMARY KEY, b int)",
        "INSERT INTO source VALUES (1, 10)",
        "CREATE PUBLICATION pub FOR TABLE t1, done");
    List<String> dmls = Arrays.asList(
        "INSERT INTO t1 SELECT * FROM source",
        "UPDATE t1 SET b = 11",
        "UPDATE t1 SET a = 2",
        "INSERT INTO t1 VALUES (2, 12) ON CONFLICT (a) DO UPDATE SET b = EXCLUDED.b",
        "WITH d AS (DELETE FROM t1 WHERE a = 2 RETURNING *) SELECT * FROM d");
    List<String> statements = new ArrayList<>();
    statements.add("BEGIN");
    statements.addAll(dmls);
    statements.add("TRUNCATE t1");
    statements.addAll(dmls);
    statements.add("COMMIT");
    createSlot(SLOT);
    execute(statements.toArray(new String[0]));
    execute("INSERT INTO done VALUES (1)");
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      List<String> received = reader.readUntilDone();
      // The changes after the TRUNCATE repeat those before it.
      int truncate = received.indexOf("TRUNCATE t1");
      assertTrue("No TRUNCATE in " + received, truncate > 0);
      List<String> before = received.subList(1, truncate);
      assertTrue("Too few changes: " + received, before.size() >= dmls.size());
      assertEquals(before, received.subList(truncate + 1, received.size() - 1));
    }
  }

  @Test
  public void testStatementContexts() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE TABLE referenced (a int PRIMARY KEY)",
        "CREATE TABLE referencing (a int PRIMARY KEY REFERENCES referenced)",
        "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS "
            + "$$ BEGIN INSERT INTO t1 VALUES (1); TRUNCATE t1; INSERT INTO t1 VALUES (2); END $$",
        "CREATE PROCEDURE p() LANGUAGE plpgsql AS "
            + "$$ BEGIN TRUNCATE t1; COMMIT; INSERT INTO t1 VALUES (3); TRUNCATE t1; END $$",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    execute(
        "SELECT f()",
        "CALL p()",
        "DO $$ BEGIN EXECUTE 'TRUNCATE t1'; INSERT INTO t1 VALUES (4); END $$",
        // The block with the exception is a rolled back subtransaction.
        "DO $$ BEGIN BEGIN TRUNCATE t1; RAISE EXCEPTION 'x'; EXCEPTION WHEN OTHERS THEN NULL; END;"
            + " INSERT INTO t1 VALUES (5); END $$",
        // One implicit transaction.
        "INSERT INTO t1 VALUES (6); TRUNCATE t1; INSERT INTO t1 VALUES (7)",
        "DO $$ BEGIN BEGIN TRUNCATE referenced; EXCEPTION WHEN OTHERS THEN NULL; END;"
            + " INSERT INTO t1 VALUES (8); END $$");
    try (PreparedStatement stmt = connection.prepareStatement("TRUNCATE t1")) {
      stmt.execute();
      stmt.execute();
    }
    assertSlotSends(Arrays.asList(
        "BEGIN", "INSERT t1(1)", "TRUNCATE t1", "INSERT t1(2)", "COMMIT",
        "BEGIN", "TRUNCATE t1", "COMMIT",
        "BEGIN", "INSERT t1(3)", "TRUNCATE t1", "COMMIT",
        "BEGIN", "TRUNCATE t1", "INSERT t1(4)", "COMMIT",
        "BEGIN", "INSERT t1(5)", "COMMIT",
        "BEGIN", "INSERT t1(6)", "TRUNCATE t1", "INSERT t1(7)", "COMMIT",
        "BEGIN", "INSERT t1(8)", "COMMIT",
        "BEGIN", "TRUNCATE t1", "COMMIT",
        "BEGIN", "TRUNCATE t1", "COMMIT"));
  }

  @Test
  public void testIsolationLevels() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    List<String> expected = new ArrayList<>();
    for (String level : Arrays.asList("READ COMMITTED", "REPEATABLE READ", "SERIALIZABLE")) {
      execute(
          "BEGIN ISOLATION LEVEL " + level,
          "INSERT INTO t1 VALUES (1)",
          "TRUNCATE t1",
          "INSERT INTO t1 VALUES (1)",
          "TRUNCATE t1",
          "COMMIT");
      expected.addAll(Arrays.asList(
          "BEGIN", "INSERT t1(1)", "TRUNCATE t1", "INSERT t1(1)", "TRUNCATE t1", "COMMIT"));
    }
    assertSlotSends(expected);
  }

  @Test
  public void testReplicationOrigin() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES",
        "SELECT pg_replication_origin_create('remote')");
    createSlot(SLOT);
    execute(
        "TRUNCATE t1",
        "SELECT pg_replication_origin_session_setup('remote')",
        "TRUNCATE t1",
        "SELECT pg_replication_origin_session_reset()",
        "INSERT INTO done VALUES (1)");
    // Truncates that were replicated from elsewhere are left out for origin = none.
    try (SlotReader reader = new SlotReader(SLOT, "pub", "origin", "none")) {
      assertEquals(Arrays.asList("BEGIN", "TRUNCATE t1", "COMMIT"), reader.readUntilDone());
    }
  }

  @Test
  public void testPublicationOptions() throws Exception {
    execute(
        "CREATE TABLE filtered (a int PRIMARY KEY, b int)",
        "CREATE TABLE some_columns (a int PRIMARY KEY, b int)",
        "CREATE TABLE only_truncate (a int PRIMARY KEY)",
        "CREATE TABLE twice (a int PRIMARY KEY)",
        "CREATE TABLE changing (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR TABLE done, filtered WHERE (a > 10), some_columns (a)",
        "CREATE PUBLICATION pub_truncate FOR TABLE only_truncate, twice"
            + " WITH (publish = 'truncate')",
        "CREATE PUBLICATION pub_insert FOR TABLE twice, changing WITH (publish = 'insert')");
    createSlot(SLOT);
    execute(
        // The row filter has no say in a TRUNCATE.
        "BEGIN",
        "INSERT INTO filtered VALUES (1, 1), (11, 11)",
        "TRUNCATE filtered",
        "COMMIT",
        "BEGIN",
        "INSERT INTO some_columns VALUES (1, 1)",
        "TRUNCATE some_columns",
        "COMMIT",
        "INSERT INTO only_truncate VALUES (1)",
        "TRUNCATE only_truncate",
        "BEGIN",
        "INSERT INTO twice VALUES (1)",
        "TRUNCATE twice",
        "COMMIT",
        "TRUNCATE changing",
        "ALTER PUBLICATION pub_insert SET (publish = 'insert, truncate')",
        "TRUNCATE changing",
        "ALTER PUBLICATION pub_insert DROP TABLE changing",
        "TRUNCATE changing",
        "ALTER PUBLICATION pub_insert ADD TABLE changing",
        "TRUNCATE changing",
        "INSERT INTO done VALUES (1)");
    try (SlotReader reader = new SlotReader(SLOT, "pub,pub_truncate,pub_insert")) {
      assertEquals(
          Arrays.asList(
              "BEGIN", "INSERT filtered(11, 11)", "TRUNCATE filtered", "COMMIT",
              "BEGIN", "INSERT some_columns(1)", "TRUNCATE some_columns", "COMMIT",
              "BEGIN", "TRUNCATE only_truncate", "COMMIT",
              "BEGIN", "INSERT twice(1)", "TRUNCATE twice", "COMMIT",
              "BEGIN", "TRUNCATE changing", "COMMIT",
              "BEGIN", "TRUNCATE changing", "COMMIT"),
          reader.readUntilDone());
    }
  }

  @Test
  public void testTableKinds() throws Exception {
    execute(
        "CREATE TABLE indexed (a int PRIMARY KEY, b int UNIQUE, c text)",
        "CREATE INDEX ON indexed (c, b DESC)",
        "CREATE TABLE identity_column (a int GENERATED ALWAYS AS IDENTITY PRIMARY KEY)",
        "CREATE TABLE range_key (a int, PRIMARY KEY (a ASC))",
        "CREATE TABLE inherited (a int PRIMARY KEY)",
        "CREATE TABLE \"Mixed Case\" (a int PRIMARY KEY)",
        "CREATE TABLE root (a int, b int, PRIMARY KEY (a, b)) PARTITION BY RANGE (a)",
        "CREATE TABLE middle PARTITION OF root FOR VALUES FROM (0) TO (10) PARTITION BY LIST (b)",
        "CREATE TABLE leaf PARTITION OF middle FOR VALUES IN (1)",
        "CREATE TABLE other_leaf PARTITION OF root DEFAULT",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    execute(
        "CREATE TEMP TABLE temporary (a int PRIMARY KEY)",
        "TRUNCATE temporary",
        "TRUNCATE indexed",
        "INSERT INTO indexed VALUES (1, 1, 'x')",
        "TRUNCATE identity_column RESTART IDENTITY",
        "INSERT INTO identity_column DEFAULT VALUES",
        "TRUNCATE range_key, temporary, inherited CONTINUE IDENTITY",
        "TRUNCATE ONLY \"Mixed Case\"",
        "TRUNCATE root",
        "INSERT INTO root VALUES (1, 1)",
        "TRUNCATE middle",
        "TRUNCATE leaf, root");
    assertSlotSends(Arrays.asList(
        "BEGIN", "TRUNCATE indexed", "COMMIT",
        "BEGIN", "INSERT indexed(1, 1, x)", "COMMIT",
        "BEGIN", "TRUNCATE identity_column RESTART IDENTITY", "COMMIT",
        "BEGIN", "INSERT identity_column(1)", "COMMIT",
        "BEGIN", "TRUNCATE inherited, range_key", "COMMIT",
        "BEGIN", "TRUNCATE Mixed Case", "COMMIT",
        "BEGIN", "TRUNCATE leaf, other_leaf", "COMMIT",
        "BEGIN", "INSERT leaf(1, 1)", "COMMIT",
        "BEGIN", "TRUNCATE leaf", "COMMIT",
        "BEGIN", "TRUNCATE leaf, other_leaf", "COMMIT"));
  }

  /** What a subscriber holds after applying the messages of a slot, by table oid and key. */
  private static class Subscriber {
    final Map<Integer, PgOutputRelationMessage> relations = new HashMap<>();
    final Map<Integer, Map<String, Map<String, String>>> tables = new HashMap<>();
    // Statistics and errors of the last apply().
    int numTruncates;
    int numRowChanges;
    final List<String> errors = new ArrayList<>();

    Map<String, Map<String, String>> table(int oid) {
      return tables.computeIfAbsent(oid, key -> new TreeMap<>());
    }

    private Map<String, String> row(int oid, PgOutputMessageTuple tuple) {
      Map<String, String> row = new TreeMap<>();
      for (int i = 0; i < tuple.columns.size(); ++i) {
        String value = textValue(tuple.columns.get(i));
        if (value != null) {
          row.put(relations.get(oid).columns.get(i).name, value);
        }
      }
      return row;
    }

    // allowResentRows: ALTER TABLE sends the rows again when it rewrites the table (#31636).
    void apply(List<PgOutputMessage> messages, boolean allowResentRows) {
      numTruncates = 0;
      numRowChanges = 0;
      errors.clear();
      for (PgOutputMessage message : messages) {
        if (message instanceof PgOutputRelationMessage) {
          PgOutputRelationMessage relation = (PgOutputRelationMessage) message;
          relations.put(relation.oid, relation);
        } else if (message instanceof PgOutputInsertMessage) {
          PgOutputInsertMessage insert = (PgOutputInsertMessage) message;
          Map<String, String> row = row(insert.oid, insert.tuple);
          if (table(insert.oid).put(row.get("a"), row) != null && !allowResentRows) {
            errors.add("Duplicate key: " + message);
          }
          ++numRowChanges;
        } else if (message instanceof PgOutputUpdateMessage) {
          PgOutputUpdateMessage update = (PgOutputUpdateMessage) message;
          Map<String, String> row = row(update.oid, update.new_tuple);
          if (table(update.oid).put(row.get("a"), row) == null) {
            errors.add("No row to update: " + message);
          }
          ++numRowChanges;
        } else if (message instanceof PgOutputDeleteMessage) {
          PgOutputDeleteMessage delete = (PgOutputDeleteMessage) message;
          if (table(delete.oid).remove(row(delete.oid, delete.oldTuple).get("a")) == null) {
            errors.add("No row to delete: " + message);
          }
          ++numRowChanges;
        } else if (message instanceof PgOutputTruncateMessage) {
          for (int oid : ((PgOutputTruncateMessage) message).oids) {
            if (!relations.containsKey(oid)) {
              errors.add("Unknown table: " + message);
            }
            table(oid).clear();
          }
          ++numTruncates;
        }
      }
    }
  }

  private int getOid(String table) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      return getSingleRow(stmt, "SELECT '" + table + "'::regclass::oid::int").getInt(0);
    }
  }

  /** The rows of a table, in the form of Subscriber.table(). */
  private Map<String, Map<String, String>> readTable(String table) throws Exception {
    Map<String, Map<String, String>> rows = new TreeMap<>();
    try (Statement stmt = connection.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT * FROM " + table)) {
      while (rs.next()) {
        Map<String, String> row = new TreeMap<>();
        for (int i = 1; i <= rs.getMetaData().getColumnCount(); ++i) {
          if (rs.getString(i) != null) {
            row.put(rs.getMetaData().getColumnName(i), rs.getString(i));
          }
        }
        rows.put(row.get("a"), row);
      }
    }
    return rows;
  }

  private enum Step { UPSERT, UPDATE, DELETE, TRUNCATE, ADD_COLUMN, DROP_COLUMN, REWRITE, INDEX }

  private interface Body {
    void run() throws Exception;
  }

  /** Runs sequences of steps on a table t1 and compares it with a subscriber after each. */
  private class CombinationRunner implements AutoCloseable {
    final SlotReader reader;
    final Subscriber subscriber = new Subscriber();
    final List<String> failures = new ArrayList<>();
    final int oid;
    int counter = 0;
    int numSequences = 0;
    boolean bigint = false;
    boolean hasIndex = false;
    // Of the current sequence.
    int numTruncates;
    int numRowChanges;

    CombinationRunner() throws Exception {
      execute(
          "CREATE TABLE t1 (a int PRIMARY KEY, b int) SPLIT INTO 1 TABLETS",
          "CREATE PUBLICATION pub FOR ALL TABLES");
      createSlot(SLOT);
      oid = getOid("t1");
      reader = new SlotReader(SLOT, "pub");
    }

    private String lastAddedColumn() throws Exception {
      try (Statement stmt = connection.createStatement()) {
        return getSingleRow(stmt, "SELECT max(attname::text) FROM pg_attribute WHERE attrelid = "
            + oid + " AND attname LIKE 'c%' AND attnum > 0 AND NOT attisdropped").getString(0);
      }
    }

    void run(Step step) throws Exception {
      ++counter;
      String column;
      switch (step) {
        case UPSERT:
          column = lastAddedColumn();
          update("INSERT INTO t1 (a, b" + (column == null ? "" : ", " + column) + ") SELECT i, "
              + counter + (column == null ? "" : ", i") + " FROM generate_series(1, 2) i"
              + " ON CONFLICT (a) DO UPDATE SET b = EXCLUDED.b");
          break;
        case UPDATE:
          update("UPDATE t1 SET b = " + counter);
          break;
        case DELETE:
          update("DELETE FROM t1 WHERE a = 1");
          break;
        case TRUNCATE:
          execute("TRUNCATE t1");
          ++numTruncates;
          break;
        case ADD_COLUMN:
          execute(String.format("ALTER TABLE t1 ADD COLUMN c%06d int", counter));
          break;
        case DROP_COLUMN:
          column = lastAddedColumn();
          if (column != null) {
            execute("ALTER TABLE t1 DROP COLUMN " + column);
          }
          break;
        case REWRITE:
          bigint = !bigint;
          execute("ALTER TABLE t1 ALTER COLUMN b TYPE " + (bigint ? "bigint" : "int"));
          break;
        case INDEX:
          hasIndex = !hasIndex;
          execute(hasIndex ? "CREATE INDEX NONCONCURRENTLY t1_b ON t1 (b)" : "DROP INDEX t1_b");
          break;
      }
    }

    private void update(String dml) throws Exception {
      try (Statement stmt = connection.createStatement()) {
        numRowChanges += stmt.executeUpdate(dml);
      }
    }

    void check(String name, boolean hasRewrite, Body body) throws Exception {
      LOG.info("Sequence {}", name);
      ++numSequences;
      numTruncates = 0;
      numRowChanges = 0;
      final boolean oldBigint = bigint;
      final boolean oldHasIndex = hasIndex;
      try {
        body.run();
      } catch (SQLException e) {
        failures.add(name + ": " + e.getMessage());
        execute("ROLLBACK");
        bigint = oldBigint;
        hasIndex = oldHasIndex;
      }
      execute("INSERT INTO done VALUES (" + numSequences + ")");
      subscriber.apply(reader.readMessagesUntilDone(), hasRewrite);

      Map<String, Map<String, String>> source = readTable("t1");
      Map<String, Map<String, String>> target = subscriber.table(oid);
      // The subscriber learns of a dropped column with the next change.
      try (Statement stmt = connection.createStatement();
           ResultSet rs = stmt.executeQuery("SELECT * FROM t1 LIMIT 0")) {
        List<String> columns = new ArrayList<>();
        for (int i = 1; i <= rs.getMetaData().getColumnCount(); ++i) {
          columns.add(rs.getMetaData().getColumnName(i));
        }
        target.values().forEach(row -> row.keySet().retainAll(columns));
      }
      for (String error : subscriber.errors) {
        failures.add(name + ": " + error);
      }
      if (!source.equals(target)) {
        failures.add(name + ": subscriber has " + target + ", source has " + source);
      }
      if (subscriber.numTruncates != numTruncates) {
        failures.add(name + ": " + subscriber.numTruncates + " of " + numTruncates + " truncates");
      }
      if (!hasRewrite && subscriber.numRowChanges != numRowChanges) {
        failures.add(name + ": " + subscriber.numRowChanges + " of " + numRowChanges
            + " row changes");
      }
      // So that one failure does not cause more in the next sequences.
      subscriber.tables.put(oid, new TreeMap<>(source));
    }

    @Override
    public void close() throws Exception {
      reader.close();
      LOG.info("Ran {} sequences, {} failures", numSequences, failures.size());
      assertEquals(
          "Failures:\n" + String.join("\n", failures), 0, failures.size());
    }
  }

  /** All sequences of three steps from firstSteps x Step x Step with a TRUNCATE. */
  private void runCombinations(boolean inTransaction, Step... firstSteps) throws Exception {
    try (CombinationRunner runner = new CombinationRunner()) {
      for (Step first : firstSteps) {
        for (Step second : Step.values()) {
          for (Step third : Step.values()) {
            List<Step> steps = Arrays.asList(first, second, third);
            if (!steps.contains(Step.TRUNCATE)) {
              continue;
            }
            runner.check(steps.toString(), steps.contains(Step.REWRITE), () -> {
              // Rows for the first step to work on.
              runner.run(Step.UPSERT);
              if (inTransaction) {
                execute("BEGIN");
              }
              for (Step step : steps) {
                runner.run(step);
              }
              if (inTransaction) {
                execute("COMMIT");
              }
              runner.run(Step.UPSERT);
            });
          }
        }
      }
    }
  }

  @Test
  public void testCombinationsInTransactionStartingWithDml() throws Exception {
    runCombinations(true /* inTransaction */, Step.UPSERT, Step.UPDATE, Step.DELETE);
  }

  @Test
  public void testCombinationsInTransactionStartingWithTruncate() throws Exception {
    runCombinations(true /* inTransaction */, Step.TRUNCATE);
  }

  @Test
  public void testCombinationsInTransactionStartingWithDdl() throws Exception {
    runCombinations(
        true /* inTransaction */, Step.ADD_COLUMN, Step.DROP_COLUMN, Step.REWRITE, Step.INDEX);
  }

  @Test
  public void testCombinationsInAutocommit() throws Exception {
    runCombinations(false /* inTransaction */, Step.TRUNCATE);
  }

  /** All pairs of steps with a TRUNCATE, the first one in a savepoint. */
  private void runSavepointCombinations(boolean rollback) throws Exception {
    try (CombinationRunner runner = new CombinationRunner()) {
      for (Step first : Step.values()) {
        for (Step second : Step.values()) {
          if (first != Step.TRUNCATE && second != Step.TRUNCATE) {
            continue;
          }
          boolean hasRewrite = first == Step.REWRITE || second == Step.REWRITE;
          runner.check(first + " in savepoint, " + second, hasRewrite, () -> {
            execute("BEGIN");
            runner.run(Step.UPSERT);
            execute("SAVEPOINT s");
            final int numTruncates = runner.numTruncates;
            final int numRowChanges = runner.numRowChanges;
            final boolean bigint = runner.bigint;
            final boolean hasIndex = runner.hasIndex;
            runner.run(first);
            if (rollback) {
              execute("ROLLBACK TO SAVEPOINT s");
              runner.numTruncates = numTruncates;
              runner.numRowChanges = numRowChanges;
              runner.bigint = bigint;
              runner.hasIndex = hasIndex;
            } else {
              execute("RELEASE SAVEPOINT s");
            }
            runner.run(second);
            runner.run(Step.UPSERT);
            execute("COMMIT");
          });
        }
      }
    }
  }

  @Test
  public void testCombinationsWithSavepointRollback() throws Exception {
    runSavepointCombinations(true /* rollback */);
  }

  @Test
  public void testCombinationsWithSavepointRelease() throws Exception {
    runSavepointCombinations(false /* rollback */);
  }

  // Pairs of TRUNCATE statements over tables that depend on each other, with rows around them.
  @Test
  public void testCombinationsOfTruncateStatements() throws Exception {
    List<String> tables = Arrays.asList("parent", "child", "leaf1", "leaf2");
    execute(
        "CREATE TABLE parent (a serial PRIMARY KEY)",
        "CREATE TABLE child (a int PRIMARY KEY REFERENCES parent)");
    createPartitionedTable();
    execute("CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    List<String> truncates = Arrays.asList(
        "TRUNCATE parent CASCADE",
        "TRUNCATE child, parent RESTART IDENTITY",
        "TRUNCATE ONLY child",
        "TRUNCATE root",
        "TRUNCATE leaf1 RESTART IDENTITY CASCADE",
        "TRUNCATE leaf2, child, leaf2");
    // Fails on the subscriber as a duplicate key when a TRUNCATE is lost or misplaced.
    String[] insertMissingRows = {
        "INSERT INTO parent VALUES (1) ON CONFLICT DO NOTHING",
        "INSERT INTO child VALUES (1) ON CONFLICT DO NOTHING",
        "INSERT INTO root VALUES (1), (11) ON CONFLICT DO NOTHING"};
    List<String> failures = new ArrayList<>();
    Subscriber subscriber = new Subscriber();
    int numPairs = 0;
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      for (String first : truncates) {
        for (String second : truncates) {
          for (boolean inTransaction : new boolean[] {true, false}) {
            if (inTransaction) {
              execute("BEGIN");
            }
            execute(insertMissingRows);
            execute(first);
            execute(insertMissingRows);
            execute(second);
            execute(insertMissingRows);
            if (inTransaction) {
              execute("COMMIT");
            }
            execute("INSERT INTO done VALUES (" + ++numPairs + ")");
            subscriber.apply(reader.readMessagesUntilDone(), false /* allowResentRows */);
            String name = first + "; " + second + (inTransaction ? " in a transaction" : "");
            subscriber.errors.forEach(error -> failures.add(name + ": " + error));
            if (subscriber.numTruncates != 2) {
              failures.add(name + ": " + subscriber.numTruncates + " truncates");
            }
            for (String table : tables) {
              Map<String, Map<String, String>> source = readTable(table);
              if (!source.equals(subscriber.table(getOid(table)))) {
                failures.add(name + ": " + table + " differs: "
                    + subscriber.table(getOid(table)) + ", source has " + source);
              }
              subscriber.tables.put(getOid(table), new TreeMap<>(source));
            }
          }
        }
      }
    }
    assertEquals("Failures:\n" + String.join("\n", failures), 0, failures.size());
  }

  // DDLs that remove, replace or rename the table, or change its publication, next to a TRUNCATE.
  @Test
  public void testOtherDdlsInTransaction() throws Exception {
    execute(
        "CREATE TABLE renamed (a int PRIMARY KEY)",
        "CREATE TABLE replaced (a int PRIMARY KEY)",
        "CREATE TABLE dropped (a int PRIMARY KEY)",
        "CREATE TABLE constrained (a int PRIMARY KEY, b int)",
        "CREATE TABLE new_leaf (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createPartitionedTable();
    assertStreamed(
        Arrays.asList(
            "BEGIN", "TRUNCATE renamed", "INSERT renamed(1)", "TRUNCATE new_name",
            "INSERT new_name(2)", "COMMIT",
            "BEGIN", "TRUNCATE replaced", "TRUNCATE replaced", "INSERT replaced(1)", "COMMIT",
            "BEGIN", "INSERT dropped(1)", "TRUNCATE dropped", "COMMIT",
            "BEGIN", "INSERT constrained(1, 1)", "TRUNCATE constrained",
            "INSERT constrained(1, 2)", "COMMIT",
            "BEGIN", "TRUNCATE leaf1, leaf2, new_leaf", "INSERT new_leaf(21)", "COMMIT",
            "BEGIN", "TRUNCATE leaf2, new_leaf", "COMMIT"),
        "BEGIN",
        "TRUNCATE renamed",
        "INSERT INTO renamed VALUES (1)",
        "ALTER TABLE renamed RENAME TO new_name",
        "TRUNCATE new_name",
        "INSERT INTO new_name VALUES (2)",
        "COMMIT",
        "BEGIN",
        "TRUNCATE replaced",
        "DROP TABLE replaced",
        "CREATE TABLE replaced (a int PRIMARY KEY)",
        "TRUNCATE replaced",
        "INSERT INTO replaced VALUES (1)",
        "COMMIT",
        "BEGIN",
        "INSERT INTO dropped VALUES (1)",
        "TRUNCATE dropped",
        "DROP TABLE dropped",
        "COMMIT",
        "BEGIN",
        "INSERT INTO constrained VALUES (1, 1)",
        "ALTER TABLE constrained ALTER COLUMN b SET DEFAULT 2",
        "TRUNCATE constrained",
        "ALTER TABLE constrained ADD CONSTRAINT positive CHECK (b > 0)",
        "INSERT INTO constrained VALUES (1)",
        "COMMIT",
        "BEGIN",
        "ALTER TABLE root ATTACH PARTITION new_leaf FOR VALUES FROM (20) TO (30)",
        "TRUNCATE root",
        "INSERT INTO root VALUES (21)",
        "COMMIT",
        "BEGIN",
        "ALTER TABLE root DETACH PARTITION leaf1",
        "TRUNCATE root",
        "COMMIT");
  }

  // Other sessions write while tables are truncated. The subscriber must end up with the same rows.
  @Test
  public void testConcurrentSessions() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY, b int)",
        "CREATE TABLE t2 (a int PRIMARY KEY, b int)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    createSlot(SLOT);
    AtomicBoolean stop = new AtomicBoolean(false);
    List<Thread> writers = new ArrayList<>();
    for (int i = 0; i < 4; ++i) {
      final int key = i;
      Thread writer = new Thread(() -> {
        try (Connection conn = getConnectionBuilder().withTServer(key % 3).connect();
             Statement stmt = conn.createStatement()) {
          for (int value = 0; !stop.get(); ++value) {
            try {
              stmt.execute(String.format(
                  "INSERT INTO t%d VALUES (%d, %d) ON CONFLICT (a) DO UPDATE SET b = EXCLUDED.b",
                  1 + value % 2, key, value));
            } catch (SQLException e) {
              LOG.info("Expected to conflict with TRUNCATE", e);
            }
          }
        } catch (Exception e) {
          LOG.error("Writer failed", e);
        }
      });
      writer.start();
      writers.add(writer);
    }
    int numTruncates = 0;
    try (Statement stmt = connection.createStatement()) {
      for (int i = 0; i < 20; ++i) {
        try {
          stmt.execute(i % 3 == 0 ? "TRUNCATE t1, t2" : "TRUNCATE t" + i % 3);
          ++numTruncates;
        } catch (SQLException e) {
          LOG.info("Expected to conflict with the writers", e);
        }
        Thread.sleep(200);
      }
    } finally {
      stop.set(true);
      for (Thread writer : writers) {
        writer.join();
      }
    }
    assertTrue("No TRUNCATE succeeded", numTruncates > 0);
    execute("INSERT INTO done VALUES (1)");
    Subscriber subscriber = new Subscriber();
    try (SlotReader reader = new SlotReader(SLOT, "pub")) {
      subscriber.apply(reader.readMessagesUntilDone(), false /* allowResentRows */);
    }
    assertEquals(Collections.emptyList(), subscriber.errors);
    assertEquals(numTruncates, subscriber.numTruncates);
    assertEquals(readTable("t1"), subscriber.table(getOid("t1")));
    assertEquals(readTable("t2"), subscriber.table(getOid("t2")));
  }

  // TRUNCATE of a colocated table is blocked while a slot exists (#31908), but not by a
  // publication.
  @Test
  public void testColocatedTable() throws Exception {
    execute("CREATE DATABASE colocated_db WITH COLOCATION = true");
    try (Connection conn = getConnectionBuilder().withDatabase("colocated_db").connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
      stmt.execute("INSERT INTO t1 VALUES (1)");
      stmt.execute("TRUNCATE t1");
      assertNoRows(stmt, "SELECT * FROM t1");
      stmt.execute("INSERT INTO t1 VALUES (2)");
      stmt.execute("SELECT pg_create_logical_replication_slot('" + SLOT + "', 'pgoutput')");
      HostAndPort masterLeader = getMasterLeaderAddress();
      setServerFlag(masterLeader, "enable_truncate_cdcsdk_table", "false");
      try {
        runInvalidQuery(
            stmt, "TRUNCATE t1", "Table rewrite is not supported for colocated table");
      } finally {
        setServerFlag(masterLeader, "enable_truncate_cdcsdk_table", "true");
      }
      assertOneRow(stmt, "SELECT * FROM t1", 2);
    }
  }

  // As before the upgrade is finalized.
  @Test
  public void testAutoFlagOff() throws Exception {
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES");
    try {
      for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tserver, "ysql_yb_enable_replication_slot_truncate", "false");
      }
      waitForGuc("yb_enable_replication_slot_truncate", "off");
      assertStreamed(
          Arrays.asList("BEGIN", "INSERT t1(1)", "COMMIT", "BEGIN", "INSERT t1(2)", "COMMIT"),
          "INSERT INTO t1 VALUES (1)",
          "TRUNCATE t1",
          "INSERT INTO t1 VALUES (2)");
    } finally {
      for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tserver, "ysql_yb_enable_replication_slot_truncate", "true");
      }
      waitForGuc("yb_enable_replication_slot_truncate", "on");
    }
  }

  private void waitForGuc(String name, String value) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      long deadlineMs = System.currentTimeMillis() + 60_000;
      while (!value.equals(getSingleRow(stmt, "SHOW " + name).getString(0))) {
        if (System.currentTimeMillis() > deadlineMs) {
          throw new AssertionError(name + " is not " + value);
        }
        Thread.sleep(100);
      }
    }
  }
}
