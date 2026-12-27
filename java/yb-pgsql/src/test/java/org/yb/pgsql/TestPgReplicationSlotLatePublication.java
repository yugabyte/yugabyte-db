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
import static org.yb.AssertionWrappers.fail;

import com.yugabyte.PGConnection;
import com.yugabyte.replication.LogSequenceNumber;
import com.yugabyte.replication.PGReplicationConnection;
import com.yugabyte.replication.PGReplicationStream;
import java.nio.ByteBuffer;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.PgOutputMessageDecoder.*;
import org.yb.util.BuildTypeUtil;

/**
 * Publications created after the position a replication slot restarts from. Nothing is sent for one
 * until the stream reaches its creation. From there on, its changes are sent.
 *
 * Runs with the default flags, where a slot follows publication changes as they happen, within DDL
 * transactions too. The subclasses cover the other two ways a slot can follow them.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgReplicationSlotLatePublication extends BasePgSQLTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgReplicationSlotLatePublication.class);

  private static final long READ_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(60000);
  private static final String SLOT = "test_slot";

  private Connection replicationConn;

  /** Whether the slot reads the publications only every few seconds, not when they change. */
  protected boolean usesPeriodicRefresh() {
    return false;
  }

  /** Whether the slot applies publication changes at their place within DDL transactions. */
  protected boolean usesTransactionalDdl() {
    return true;
  }

  protected void addModeFlags(Map<String, String> flagMap) {
  }

  @Override
  protected int getInitialNumTServers() {
    return PgReplicationSlotTestUtil.NUM_TSERVERS;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    PgReplicationSlotTestUtil.addCommonTServerFlags(flagMap);
    flagMap.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_query_api");
    flagMap.put("ysql_yb_enable_replication_slot_query_api", "true");
    // pgoutput doesn't support the default, CHANGE.
    flagMap.put("ysql_yb_default_replica_identity", "DEFAULT");
    // The slot functions need object locking, which debug builds leave off.
    flagMap.put("enable_object_locking_for_table_locks", "true");
    flagMap.put("ysql_yb_ddl_transaction_block_enabled", "true");
    flagMap.put("cdcsdk_update_restart_time_interval_secs", "1");
    addModeFlags(flagMap);
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    PgReplicationSlotTestUtil.addCommonMasterFlags(flagMap);
    flagMap.put("enable_object_locking_for_table_locks", "true");
    flagMap.put("ysql_yb_ddl_transaction_block_enabled", "true");
    addModeFlags(flagMap);
    return flagMap;
  }

  @Before
  public void setUp() throws Exception {
    execute("CREATE TABLE t1 (id int PRIMARY KEY)", "CREATE TABLE t2 (id int PRIMARY KEY)");
  }

  private void execute(String... statements) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      for (String statement : statements) {
        stmt.execute(statement);
      }
    }
  }

  private void createSlot() throws Exception {
    replicationConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PgReplicationSlotTestUtil.createSlot(
        replicationConn.unwrap(PGConnection.class).getReplicationAPI(), SLOT, "pgoutput");
  }

  /** Waits until a row inserted from here on comes after a publication refresh. */
  private void waitForPeriodicRefresh() throws Exception {
    if (usesPeriodicRefresh()) {
      Thread.sleep((PgReplicationSlotTestUtil.PUBLICATION_REFRESH_INTERVAL_SEC + 1) * 1000);
    }
  }

  /** Collects the inserted rows of a stream as "table:column,column". */
  private static final class RowReader {
    private final Map<Integer, String> tables = new HashMap<>();
    private final List<String> rows = new ArrayList<>();

    void add(ByteBuffer buffer) throws Exception {
      PgOutputMessage message = PgOutputMessageDecoder.DecodeBytes(buffer);
      LOG.info("Received {}", message);
      if (message instanceof PgOutputRelationMessage) {
        PgOutputRelationMessage relation = (PgOutputRelationMessage) message;
        tables.put(relation.oid, relation.name);
      } else if (message instanceof PgOutputInsertMessage) {
        PgOutputInsertMessage insert = (PgOutputInsertMessage) message;
        rows.add(tables.get(insert.oid) + ":" + insert.tuple.columns.stream()
            .map(Object::toString).collect(Collectors.joining(",")));
      }
    }
  }

  private final class Stream implements AutoCloseable {
    private final Connection conn;
    private final PGReplicationStream stream;
    private final RowReader reader = new RowReader();

    Stream(String publications) throws Exception {
      conn = getConnectionBuilder().withTServer(0).replicationConnect();
      stream = conn.unwrap(PGConnection.class).getReplicationAPI().replicationStream()
          .logical()
          .withSlotName(SLOT)
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .withSlotOption("proto_version", 1)
          .withSlotOption("publication_names", publications)
          .start();
    }

    /** Returns all the rows received so far, once lastRow is among them. */
    List<String> readUntil(String lastRow) throws Exception {
      long deadline = System.currentTimeMillis() + READ_TIMEOUT_MS;
      while (!reader.rows.contains(lastRow)) {
        ByteBuffer buffer = stream.readPending();
        if (buffer != null) {
          reader.add(buffer);
        } else if (System.currentTimeMillis() > deadline) {
          fail("No row " + lastRow + " after " + reader.rows);
        } else {
          Thread.sleep(10);
        }
      }
      return reader.rows;
    }

    void acknowledge() throws Exception {
      stream.setAppliedLSN(stream.getLastReceiveLSN());
      stream.setFlushedLSN(stream.getLastReceiveLSN());
      stream.forceUpdateStatus();
    }

    @Override
    public void close() throws Exception {
      conn.close();
      try (Statement stmt = connection.createStatement()) {
        // The walsender exits, and lets go of the slot, some time after the connection closes.
        for (int i = 0; i < 100; i++) {
          if (getSingleRow(stmt, "SELECT count(*) FROM pg_stat_replication").getLong(0) == 0) {
            break;
          }
          Thread.sleep(100);
        }
      }
    }
  }

  private void assertStartFails(String publications, String error) throws Exception {
    try (Stream stream = new Stream(publications)) {
      stream.readUntil("none");
    } catch (SQLException e) {
      assertTrue(e.getMessage(), e.getMessage().contains(error));
      return;
    }
    fail("Streaming " + publications + " did not fail");
  }

  /** Polls a slot function until it has returned lastRow, and returns all its rows. */
  private List<String> pollUntil(String function, String publications, String lastRow)
      throws Exception {
    RowReader reader = new RowReader();
    long deadline = System.currentTimeMillis() + READ_TIMEOUT_MS;
    try (Statement stmt = connection.createStatement()) {
      while (!reader.rows.contains(lastRow)) {
        if (function.contains("peek")) {
          reader.rows.clear();
        }
        try (ResultSet rs = stmt.executeQuery(String.format(
            "SELECT data FROM %s('%s', NULL, NULL, "
                + "'proto_version', '1', 'publication_names', '%s')",
            function, SLOT, publications))) {
          while (rs.next()) {
            reader.add(ByteBuffer.wrap(rs.getBytes(1)));
          }
        }
        assertTrue("No row " + lastRow + " after " + reader.rows,
            System.currentTimeMillis() < deadline);
      }
    }
    return reader.rows;
  }

  @Test
  public void testOnlyPublication() throws Exception {
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "CREATE PUBLICATION pub FOR TABLE t1");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:2"), stream.readUntil("t1:2"));
      execute("INSERT INTO t1 VALUES (3)");
      assertEquals(Arrays.asList("t1:2", "t1:3"), stream.readUntil("t1:3"));
    }

    // Nothing was acknowledged, so the same rows come again.
    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:2", "t1:3"), stream.readUntil("t1:3"));
      stream.acknowledge();
      execute("INSERT INTO t1 VALUES (4)");
      stream.readUntil("t1:4");
    }

    try (Stream stream = new Stream("pub")) {
      List<String> rows = stream.readUntil("t1:4");
      assertTrue(rows.toString(), !rows.contains("t1:2"));
    }
  }

  @Test
  public void testStreamWaitsForChanges() throws Exception {
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "CREATE PUBLICATION pub FOR TABLE t1");

    try (Stream stream = new Stream("pub")) {
      waitForPeriodicRefresh();
      execute("INSERT INTO t1 VALUES (2)");
      assertEquals(Arrays.asList("t1:2"), stream.readUntil("t1:2"));
    }
  }

  /** Waits until a condition on the slot's row in pg_replication_slots holds. */
  private void waitForSlot(String condition) throws Exception {
    String query = String.format(
        "SELECT %s, confirmed_flush_lsn, yb_restart_time FROM pg_replication_slots "
            + "WHERE slot_name = '%s'", condition, SLOT);
    long deadline = System.currentTimeMillis() + READ_TIMEOUT_MS;
    try (Statement stmt = connection.createStatement()) {
      while (true) {
        Row row = getSingleRow(stmt, query);
        if (row.getBoolean(0)) {
          return;
        }
        assertTrue("Not reached: " + condition + ", slot: " + row,
            System.currentTimeMillis() < deadline);
        Thread.sleep(200);
      }
    }
  }

  @Test
  public void testSlotMovesPastCreation() throws Exception {
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "CREATE PUBLICATION pub FOR TABLE t1");
    String created;
    String flushed;
    try (Statement stmt = connection.createStatement()) {
      created = getSingleRow(stmt, "SELECT clock_timestamp()::text").getString(0);
      flushed = getSingleRow(stmt, "SELECT confirmed_flush_lsn::text FROM pg_replication_slots")
          .getString(0);
    }
    String restartedLater = "yb_restart_time > '" + created + "'";

    try (Stream stream = new Stream("pub")) {
      // Without any change to send.
      waitForSlot(restartedLater);

      // Reading the second row makes sure that the first one's COMMIT has arrived.
      execute("INSERT INTO t1 VALUES (2)", "INSERT INTO t1 VALUES (3)");
      assertEquals(Arrays.asList("t1:2", "t1:3"), stream.readUntil("t1:3"));
      stream.acknowledge();
      waitForSlot("confirmed_flush_lsn > '" + flushed + "'");
    }
  }

  @Test
  public void testOneOfSeveralPublications() throws Exception {
    execute("CREATE PUBLICATION pub1 FOR TABLE t1");
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "INSERT INTO t2 VALUES (1)",
        "CREATE PUBLICATION pub2 FOR TABLE t2", "INSERT INTO t1 VALUES (2)");
    waitForPeriodicRefresh();
    execute("INSERT INTO t2 VALUES (2)", "INSERT INTO t1 VALUES (3)");

    try (Stream stream = new Stream("pub1,pub2")) {
      assertEquals(Arrays.asList("t1:1", "t1:2", "t2:2", "t1:3"), stream.readUntil("t1:3"));
    }
  }

  @Test
  public void testAllTables() throws Exception {
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "CREATE PUBLICATION pub FOR ALL TABLES");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)", "CREATE TABLE t3 (id int PRIMARY KEY)");
    waitForPeriodicRefresh();
    execute("INSERT INTO t3 VALUES (1)", "INSERT INTO t2 VALUES (1)");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:2", "t3:1", "t2:1"), stream.readUntil("t2:1"));
    }
  }

  @Test
  public void testTableAddedLater() throws Exception {
    createSlot();
    execute("CREATE PUBLICATION pub");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (1)", "ALTER PUBLICATION pub ADD TABLE t1");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)");

    try (Stream stream = new Stream("pub")) {
      List<String> rows = stream.readUntil("t1:2");
      // Without DDL transactions, adding a table can also send its older rows.
      assertEquals("t1:2", rows.get(rows.size() - 1));
    }
  }

  @Test
  public void testRenamedToTheName() throws Exception {
    execute("CREATE PUBLICATION other FOR TABLE t1");
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "ALTER PUBLICATION other RENAME TO pub");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:2"), stream.readUntil("t1:2"));
    }
  }

  @Test
  public void testDroppedAndRecreated() throws Exception {
    execute("CREATE PUBLICATION pub FOR TABLE t1");
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "DROP PUBLICATION pub");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)", "CREATE PUBLICATION pub FOR TABLE t1");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (3)");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:1", "t1:3"), stream.readUntil("t1:3"));
    }
  }

  @Test
  public void testDroppedAndRecreatedWhileStreaming() throws Exception {
    execute("CREATE PUBLICATION pub FOR TABLE t1");
    createSlot();

    try (Stream stream = new Stream("pub")) {
      execute("INSERT INTO t1 VALUES (1)");
      stream.readUntil("t1:1");
      stream.acknowledge();
      execute("DROP PUBLICATION pub");
      waitForPeriodicRefresh();
      execute("INSERT INTO t1 VALUES (2)");
      // The walsender may fail here, as the publication doesn't exist now.
      Thread.sleep(2000);
    }

    execute("CREATE PUBLICATION pub FOR TABLE t1");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (3)");
    try (Stream stream = new Stream("pub")) {
      List<String> rows = stream.readUntil("t1:3");
      assertTrue(rows.toString(), !rows.contains("t1:2"));
    }
  }

  @Test
  public void testNonexistentPublication() throws Exception {
    execute("CREATE PUBLICATION pub1 FOR TABLE t1");
    createSlot();

    assertStartFails("pub2", "publication \"pub2\" does not exist");
    assertStartFails("pub1,pub2", "publication \"pub2\" does not exist");

    execute("INSERT INTO t2 VALUES (1)", "CREATE PUBLICATION pub2 FOR TABLE t2");
    waitForPeriodicRefresh();
    execute("INSERT INTO t2 VALUES (2)", "INSERT INTO t1 VALUES (1)");
    try (Stream stream = new Stream("pub1,pub2")) {
      List<String> rows = stream.readUntil("t1:1");
      if (usesPeriodicRefresh()) {
        // As with a table added to a publication, its older changes may be sent.
        rows.remove("t2:1");
      }
      assertEquals(Arrays.asList("t2:2", "t1:1"), rows);
    }
  }

  @Test
  public void testSchemaChangedBeforePublication() throws Exception {
    createSlot();
    execute("INSERT INTO t1 VALUES (1)", "ALTER TABLE t1 ADD COLUMN v text",
        "INSERT INTO t1 VALUES (2, 'b')", "CREATE PUBLICATION pub FOR TABLE t1");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (3, 'c')");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:3,c"), stream.readUntil("t1:3,c"));
    }
  }

  @Test
  public void testColocatedTables() throws Exception {
    execute("CREATE DATABASE colocated_db WITH colocation = true");
    Connection savedConnection = connection;
    try (Connection conn = getConnectionBuilder().withDatabase("colocated_db").connect()) {
      connection = conn;
      setUp();
      execute("CREATE PUBLICATION pub1 FOR TABLE t1");
      try (Connection slotConn = getConnectionBuilder().withDatabase("colocated_db")
              .replicationConnect()) {
        PGReplicationConnection replConn =
            slotConn.unwrap(PGConnection.class).getReplicationAPI();
        PgReplicationSlotTestUtil.createSlot(replConn, SLOT, "pgoutput");
        execute("INSERT INTO t1 VALUES (1)", "INSERT INTO t2 VALUES (1)",
            "CREATE PUBLICATION pub2 FOR TABLE t2");
        waitForPeriodicRefresh();
        execute("INSERT INTO t2 VALUES (2)", "INSERT INTO t1 VALUES (2)");
        List<String> rows =
            pollUntil("pg_logical_slot_get_binary_changes", "pub1,pub2", "t1:2");
        if (!usesTransactionalDdl()) {
          // As with a table added to a publication, its older changes may be sent.
          rows.remove("t2:1");
        }
        assertEquals(Arrays.asList("t1:1", "t2:2", "t1:2"), rows);
        execute("SELECT pg_drop_replication_slot('" + SLOT + "')");
      }
    } finally {
      connection = savedConnection;
    }
  }

  @Test
  public void testSlotFunctions() throws Exception {
    createSlot();
    // A call stops at the third empty response in a row, and each quiet tablet can cause one.
    execute("CREATE TABLE t3 (id int PRIMARY KEY) SPLIT INTO 1 TABLETS",
        "CREATE TABLE t4 (id int PRIMARY KEY) SPLIT INTO 1 TABLETS",
        "INSERT INTO t3 VALUES (1)");
    try (Statement stmt = connection.createStatement()) {
      for (String function : Arrays.asList(
               "pg_logical_slot_peek_binary_changes", "pg_logical_slot_get_binary_changes")) {
        runInvalidQuery(stmt, String.format(
            "SELECT * FROM %s('%s', NULL, NULL, 'proto_version', '1', 'publication_names', 'pub')",
            function, SLOT), "publication \"pub\" does not exist");
      }
    }

    execute("CREATE PUBLICATION pub FOR TABLE t3, t4");
    waitForPeriodicRefresh();
    execute("INSERT INTO t3 VALUES (2)", "INSERT INTO t4 VALUES (1)");

    List<String> expected = Arrays.asList("t3:2", "t4:1");
    assertEquals(expected, pollUntil("pg_logical_slot_peek_binary_changes", "pub", "t4:1"));
    assertEquals(expected, pollUntil("pg_logical_slot_get_binary_changes", "pub", "t4:1"));

    execute("INSERT INTO t3 VALUES (3)", "INSERT INTO t4 VALUES (2)");
    assertEquals(Arrays.asList("t3:3", "t4:2"),
        pollUntil("pg_logical_slot_get_binary_changes", "pub", "t4:2"));
  }

  @Test
  public void testCreatedInTransaction() throws Exception {
    createSlot();
    execute("BEGIN", "INSERT INTO t1 VALUES (1)", "CREATE PUBLICATION pub FOR TABLE t1", "COMMIT");
    waitForPeriodicRefresh();
    execute("INSERT INTO t1 VALUES (2)");

    try (Stream stream = new Stream("pub")) {
      assertEquals(Arrays.asList("t1:2"), stream.readUntil("t1:2"));
    }
  }
}
