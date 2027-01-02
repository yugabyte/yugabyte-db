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

import static org.junit.Assume.assumeFalse;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.common.net.HostAndPort;
import com.google.gson.JsonArray;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import com.yugabyte.PGConnection;
import com.yugabyte.copy.CopyDual;
import com.yugabyte.replication.LogSequenceNumber;
import com.yugabyte.replication.PGReplicationConnection;
import com.yugabyte.replication.PGReplicationStream;
import com.yugabyte.util.PSQLException;
import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.Statement;
import java.time.Instant;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Collectors;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Ignore;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.LocatedTablet;
import org.yb.client.TestUtils;
import org.yb.client.YBClient;
import org.yb.master.MasterDdlOuterClass.ListTablesResponsePB.TableInfo;
import org.yb.master.MasterTypes.RelationType;
import org.yb.pgsql.PgOutputMessageDecoder.*;
import org.yb.util.BuildTypeUtil;

@RunWith(value = YBTestRunner.class)
public class TestPgReplicationSlot extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgReplicationSlot.class);

  private static int kMultiplier = BuildTypeUtil.nonSanitizerVsSanitizer(1, 3);
  private static int kPublicationRefreshIntervalSec =
      PgReplicationSlotTestUtil.PUBLICATION_REFRESH_INTERVAL_SEC;

  protected static final String YB_OUTPUT_PLUGIN_NAME =
      PgReplicationSlotTestUtil.YB_OUTPUT_PLUGIN_NAME;

  private static final String PG_OUTPUT_PLUGIN_NAME = "pgoutput";

  private static final String HASH_RANGE_SLOT_OPTION = "hash_range";

  private static final String WAL2JSON_PLUGIN_NAME = "wal2json";

  @Override
  protected int getInitialNumTServers() {
    return PgReplicationSlotTestUtil.NUM_TSERVERS;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    PgReplicationSlotTestUtil.addCommonTServerFlags(flagMap);
    return flagMap;
  }

  // TServer flags with the (preview) replication slot exclusive advisory lock enabled. The flag
  // must be allowlisted in the same map; otherwise the tserver refuses to start.
  private Map<String, String> getTServerFlagsWithExclusiveLock() {
    Map<String, String> flagMap = getTServerFlags();
    flagMap.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_exclusive_lock");
    flagMap.put("ysql_yb_enable_replication_slot_exclusive_lock", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    PgReplicationSlotTestUtil.addCommonMasterFlags(flagMap);
    return flagMap;
  }

  // A fresh cluster's LISTEN/NOTIFY bootstrap DDL in yb_system must commit before a slot's
  // consistent snapshot; otherwise its empty catalog transaction takes an xid and two LSNs in the
  // stream and shifts every expected LSN and xid.
  @Before
  public void waitForListenNotifyBootstrapBeforeTest() throws Exception {
    waitForListenNotifyBootstrap();
  }

  @Override
  public void restartClusterWithFlags(Map<String, String> additionalMasterFlags,
      Map<String, String> additionalTserverFlags) throws Exception {
    super.restartClusterWithFlags(additionalMasterFlags, additionalTserverFlags);
    waitForListenNotifyBootstrap();
  }

  private static final String PUBLICATION_SCOPED_SLOTS_FLAG =
      "TEST_cdcsdk_enable_publication_scoped_replication_slots";

  // Masters check the flag when binding a slot; postgres gets it from the tserver at startup.
  private void restartClusterWithPublicationScopedSlots() throws Exception {
    Map<String, String> masterFlags = super.getMasterFlags();
    masterFlags.put(PUBLICATION_SCOPED_SLOTS_FLAG, "true");
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put(PUBLICATION_SCOPED_SLOTS_FLAG, "true");
    restartClusterWithFlags(masterFlags, tserverFlags);
  }

  private void assertReplicationSlotExists(String slotName, boolean expectedExists)
      throws Exception {
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery(
          "SELECT count(*) FROM pg_replication_slots WHERE slot_name = '" + slotName + "'");
      assertTrue(res.next());
      assertEquals("Unexpected pg_replication_slots state for slot " + slotName,
          expectedExists ? 1 : 0, res.getInt(1));
    }
  }

  // TODO(#38782): Remove this and the test paths for the flag off, now that it is a default-on
  // AutoFlag.
  // With transactional DDL, catalog transactions such as DDLs also take LSNs and transaction ids.
  private boolean isTransactionalDdlEnabled() throws Exception {
    return "true".equals(miniCluster.getClient().getFlag(
        miniCluster.getTabletServers().keySet().iterator().next(),
        "ysql_yb_enable_replication_slot_transactional_ddl"));
  }

  void createSlot(PGReplicationConnection replConnection, String slotName, String pluginName)
      throws Exception {
    PgReplicationSlotTestUtil.createSlot(replConnection, slotName, pluginName);
  }

  @Test
  public void createAndDropFromDifferentTservers() throws Exception {
    Connection conn1 = getConnectionBuilder().withTServer(0).connect();
    Connection conn2 = getConnectionBuilder().withTServer(1).connect();

    try (Statement statement = conn1.createStatement()) {
      statement.execute("select pg_create_logical_replication_slot('test_slot', 'pgoutput')");
    }
    try (Statement statement = conn2.createStatement()) {
      statement.execute("select pg_drop_replication_slot('test_slot')");
    }
    try (Statement statement = conn1.createStatement()) {
      statement.execute("select pg_create_logical_replication_slot('test_slot', 'pgoutput')");
    }
    try (Statement statement = conn2.createStatement()) {
      statement.execute("select pg_drop_replication_slot('test_slot')");
    }
  }

  @Test
  public void createStreamAndDropSlot() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE test_table (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION test_pub FOR TABLE test_table");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, "test_slot", YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, 'hello')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName("test_slot")
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "test_pub")
        .start();

    receiveMessage(stream, 4);
    stream.close();
    replConnection.dropReplicationSlot("test_slot");
    conn.close();
  }

  @Test
  public void replicationConnectionCreateDrop() throws Exception {
    String[] wal_levels = {"minimal", "replica", "logical"};
    for (String wal_level : wal_levels) {
      LOG.info("Testing replicationConnectionCreateDrop with wal_level = {}", wal_level);
      Map<String, String> tserverFlags = super.getTServerFlags();
      tserverFlags.put("ysql_pg_conf", String.format("wal_level=%s", wal_level));
      restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

      Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
      PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

      replConnection.createReplicationSlot()
          .logical()
          .withSlotName("test_slot_repl_conn")
          .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
          .make();
      replConnection.dropReplicationSlot("test_slot_repl_conn");
    }
  }

  @Test
  public void replicationConnectionCreateTemporaryUnsupported() throws Exception {
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    String expectedErrorMessage = "Temporary replication slot is not yet supported";

    boolean exceptionThrown = false;
    try {
      replConnection.createReplicationSlot()
          .logical()
          .withSlotName("test_slot_repl_conn_temporary")
          .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
          .withTemporaryOption()
          .make();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  @Test
  public void replicationConnectionCreatePhysicalUnsupported() throws Exception {
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    String expectedErrorMessage = "YSQL only supports logical replication slots";

    boolean exceptionThrown = false;
    try {
      replConnection.createReplicationSlot()
          .physical()
          .withSlotName("test_slot_repl_conn_temporary")
          .make();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  protected List<PgOutputMessage> receiveMessage(PGReplicationStream stream, int count)
      throws Exception {
    return PgReplicationSlotTestUtil.receiveMessage(stream, count);
  }

  private List<PgOutputMessage> CreateMessages(PgOutputMessage... messages) {
    return Arrays.asList(messages);
  }

  private static String toString(ByteBuffer buffer) {
    int offset = buffer.arrayOffset();
    byte[] source = buffer.array();
    int length = source.length - offset;

    return new String(source, offset, length);
  }

  private List<String> receiveStringMessages(PGReplicationStream stream, int count)
      throws Exception {
    List<String> result = new ArrayList<String>(count);
    for (int index = 0; index < count; index++) {
      String message = toString(stream.read());
      result.add(message);
      LOG.info("Row = {}", message);
    }

    return result;
  }

  private void validateChange(JsonObject jsonObject, int origin_id, int count) {
    assertEquals(jsonObject.get("origin").getAsInt(), origin_id);
    assertEquals(jsonObject.getAsJsonArray("change").size(), count);
  }

  private PGReplicationStream openStream(
      Connection conn, String slotName, String pubName, int walSenderTimeoutMs) throws Exception {
    if (walSenderTimeoutMs > 0) {
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("SET wal_sender_timeout = " + walSenderTimeoutMs);
        stmt.execute("SET yb_test_walsender_keepalive_after_each_record = true");
      }
    }
    return conn.unwrap(PGConnection.class).getReplicationAPI().replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", pubName)
        .withStatusInterval(60, TimeUnit.SECONDS)
        .start();
  }

  private int drainInserts(PGReplicationStream stream, long deadlineMs) throws Exception {
    int inserts = 0;
    while (System.currentTimeMillis() < deadlineMs) {
      ByteBuffer buf = stream.readPending();
      if (buf == null) {
        Thread.sleep(50);
        continue;
      }
      if (buf.array()[buf.arrayOffset()] == 'I') {
        inserts++;
      }
    }
    return inserts;
  }

  // TODO(#20726): Add more test cases covering:
  // 1. INSERTs in a BEGIN/COMMIT block
  // 2. Single shard transactions
  // 3. Transactions with savepoints (commit/abort subtxns)
  // 4. Transactions after table rewrite operations like ADD PRIMARY KEY
  // 5. Add a table with REPLICA IDENTITY NOTHING.

  void testReplicationConnectionConsumption(String slotName, String pluginName) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
        stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");
        // CHANGE is the default but we do it explicitly so that the tests do not need changing if
        // we change the default
        stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
      }
      stmt.execute("CREATE TABLE t2 (a int primary key, b text, c bool)");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text, c bool)");

      stmt.execute("ALTER TABLE t2 REPLICA IDENTITY DEFAULT");
      stmt.execute("ALTER TABLE t3 REPLICA IDENTITY FULL");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, pluginName);
    try (Statement stmt = connection.createStatement()) {
      // Do more than 2 DMLs, since replicationConnectionConsumptionMultipleBatches tests the
      // case when #records > cdcsdk_max_consistent_records.
      if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
        stmt.execute("INSERT INTO t1 VALUES(1, 'abcd', true)");
        stmt.execute("INSERT INTO t1 VALUES(2, 'defg', true)");
        stmt.execute("INSERT INTO t1 VALUES(3, 'hijk', false)");
      }
      stmt.execute("INSERT INTO t2 VALUES(1, 'abcd', true)");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg', true)");
      stmt.execute("INSERT INTO t3 VALUES(1, 'abcd', true)");
      stmt.execute("INSERT INTO t3 VALUES(2, 'defg', true)");

      if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
        stmt.execute("UPDATE t1 SET b = 'updated_abcd' WHERE a = 1");
        stmt.execute("UPDATE t1 SET b = NULL, c = false WHERE a = 2");
      }
      stmt.execute("UPDATE t2 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("UPDATE t2 SET b = NULL, c = false WHERE a = 2");
      stmt.execute("UPDATE t3 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("UPDATE t3 SET b = NULL, c = false WHERE a = 2");

      if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
        stmt.execute("DELETE FROM t1 WHERE a = 2");
      }

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t2 VALUES (3, 'ghij', true)");
      stmt.execute("UPDATE t2 SET b = 'updated_ghij', c = false WHERE a = 3");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t2 VALUES (4, 'jklm', true)");
      stmt.execute("DELETE FROM t2 WHERE a = 4");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t3 VALUES (3, 'ghij', true)");
      stmt.execute("UPDATE t3 SET b = 'updated_ghij', c = false WHERE a = 3");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t3 VALUES (4, 'jklm', true)");
      stmt.execute("DELETE FROM t3 WHERE a = 4");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 3 Relation, 7 * 3 (begin, insert and commit), 3 * 3 * 2 (begin, update and commit), 1 * 3
    // (begin, delete, commit).
    if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
      result.addAll(receiveMessage(stream, 61));
    } else {
      result.addAll(receiveMessage(stream, 42));
    }


    // LSN Values of change records start from 2 in YSQL. LSN 1 is reserved for all snapshot
    // records.
    // Note that the LSN value passed in the BEGIN message is the commit_lsn of the
    // transaction, so it is set to "0/4" in this case as the first transaction contains the
    // following records: BEGIN(2) RELATION(NO LSN) INSERT(3) COMMIT(4).
    List<PgOutputMessage> expectedResult;
    if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
      expectedResult = new ArrayList<PgOutputMessage>() {
        {
          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c' /* replicaIdentity */,
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 25),
              PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("abcd"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("defg"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("3"),
              new PgOutputMessageTupleColumnValue("hijk"),
              new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/D"), 5));
          add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'd' /* replicaIdentity */,
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 25),
              PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("abcd"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/D"), LogSequenceNumber.valueOf("0/E")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/10"), 6));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("defg"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/10"), LogSequenceNumber.valueOf("0/11")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/13"), 7));
          add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'f' /* replicaIdentity */,
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 25),
              PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("abcd"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/13"), LogSequenceNumber.valueOf("0/14")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/16"), 8));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("defg"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/16"), LogSequenceNumber.valueOf("0/17")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/19"), 9));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in CHANGE, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("updated_abcd"),
                // Column 'c' was not modified, so it is sent as untouched toasted.
                new PgOutputMessageTupleColumnToasted()))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/19"), LogSequenceNumber.valueOf("0/1A")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/1C"), 10));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in CHANGE, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                // Column 'b' was explicitly set to NULL, so it is sent as NULL.
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/1C"), LogSequenceNumber.valueOf("0/1D")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/1F"), 11));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("updated_abcd"),
                // Even though column 'c' was not modified, all columns are sent in DEFAULT.
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/1F"), LogSequenceNumber.valueOf("0/20")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/22"), 12));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/22"), LogSequenceNumber.valueOf("0/23")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/25"), 13));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                // All columns for before image in FULL, same as in PG.
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("updated_abcd"),
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/25"), LogSequenceNumber.valueOf("0/26")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/28"), 14));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                // All columns for before image in FULL, same as in PG.
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/28"), LogSequenceNumber.valueOf("0/29")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/2B"), 15));
          add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnNull()))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/2B"), LogSequenceNumber.valueOf("0/2C")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/2F"), 16));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("3"),
              new PgOutputMessageTupleColumnValue("ghij"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("updated_ghij"),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/2F"), LogSequenceNumber.valueOf("0/30")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/33"), 17));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("4"),
              new PgOutputMessageTupleColumnValue("jklm"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnNull()))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/33"), LogSequenceNumber.valueOf("0/34")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/37"), 18));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("3"),
              new PgOutputMessageTupleColumnValue("ghij"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("ghij"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("updated_ghij"),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/37"), LogSequenceNumber.valueOf("0/38")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/3B"), 19));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("4"),
              new PgOutputMessageTupleColumnValue("jklm"),
              new PgOutputMessageTupleColumnValue("t")))));
          // The full old row is found within the transaction, so it is sent as 'O', not 'K'.
          add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ false,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("jklm"),
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/3B"), LogSequenceNumber.valueOf("0/3C")));
        }
      };
    } else {
      expectedResult = new ArrayList<PgOutputMessage>() {
        {
          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
          add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'd' /* replicaIdentity */,
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 25),
              PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("abcd"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("defg"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
          add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'f' /* replicaIdentity */,
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 25),
              PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("abcd"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/D"), 5));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("defg"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/D"), LogSequenceNumber.valueOf("0/E")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/10"), 6));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("updated_abcd"),
                // Even though column 'c' was not modified, all columns are sent in DEFAULT.
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/10"), LogSequenceNumber.valueOf("0/11")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/13"), 7));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/13"), LogSequenceNumber.valueOf("0/14")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/16"), 8));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                // All columns for before image in FULL, same as in PG.
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("updated_abcd"),
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/16"), LogSequenceNumber.valueOf("0/17")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/19"), 9));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                // All columns for before image in FULL, same as in PG.
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/19"), LogSequenceNumber.valueOf("0/1A")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/1D"), 10));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("3"),
              new PgOutputMessageTupleColumnValue("ghij"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputUpdateMessage.CreateForComparison(
            // No before image in DEFAULT, so old tuple comes out as null.
            null,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("updated_ghij"),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/1D"), LogSequenceNumber.valueOf("0/1E")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/21"), 11));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("4"),
              new PgOutputMessageTupleColumnValue("jklm"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnNull(),
                new PgOutputMessageTupleColumnNull()))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/21"), LogSequenceNumber.valueOf("0/22")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/25"), 12));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("3"),
              new PgOutputMessageTupleColumnValue("ghij"),
              new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputUpdateMessage.CreateForComparison(
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                // Before image in FULL is the row written by the INSERT earlier in the same
                // transaction (cdc_enable_intra_transactional_before_image), same as in PG.
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("ghij"),
                new PgOutputMessageTupleColumnValue("t"))),
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("updated_ghij"),
                new PgOutputMessageTupleColumnValue("f")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/25"), LogSequenceNumber.valueOf("0/26")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/29"), 13));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("4"),
              new PgOutputMessageTupleColumnValue("jklm"),
              new PgOutputMessageTupleColumnValue("t")))));
          // The full old row is found within the transaction, so it is sent as 'O', not 'K'.
          add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ false,
            new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("jklm"),
                new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/29"), LogSequenceNumber.valueOf("0/2A")));
        }
      };
    }
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testReplicationConnectionConsumptionWithCreateIndex() throws Exception {
    Map<String, String> masterFlags = super.getMasterFlags();
    masterFlags.put("master_ysql_operation_lease_ttl_ms", "10000");
    restartClusterWithFlags(masterFlags, Collections.emptyMap());

    final String slotName = "test_slot";
    final String pluginName = YB_OUTPUT_PLUGIN_NAME;

    try (Statement stmt = connection.createStatement()) {
      // Drop the table if it exists to ensure that we are starting with a clean slate.
      // This is important as we have seen previous instances where if an earlier tests
      // fails without dropping the table, it causes a cascading failure for other tests
      // which use the same table name.
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");

      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    PGReplicationConnection replConnection = getConnectionBuilder().withTServer(0)
                                                .replicationConnect()
                                                .unwrap(PGConnection.class)
                                                .getReplicationAPI();

    createSlot(replConnection, slotName, pluginName);

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (generate_series(1, 1000), 'lmno', false)");
      stmt.execute("ALTER TABLE t1 ADD COLUMN txt_col TEXT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 1 Relation, 1 + 1000 + 1 (begin, 1000 inserts, commit), 1 Relation.
    final int totalMessagesBeforeIndexCreation = 1004;

    // We will only consume a few records and then create an index on the table without
    // consuming the ALTER (RELATION) message. This will test that the index creation
    // process is not blocked by the catalog version change.
    result.addAll(receiveMessage(stream, totalMessagesBeforeIndexCreation - 1 /* RELATION */));

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE INDEX idx_t1 ON t1(a)");
      stmt.execute("INSERT INTO t1 VALUES (1001, 'pqrs', true, 'text_col_val')");
    }

    // Consume the remaining messages.
    result.addAll(receiveMessage(stream, 4 /* RELATION + BEGIN + INSERT + COMMIT */));

    // Check for the expected messages count, we are not verifying the values of the
    // messages here as there are plenty of other tests which do so and this test is
    // specifically meant to verify the index creation process.
    // There will be total totalMessagesBeforeIndexCreation + 3 messages in the stream.
    // 1 Relation, 1 + 1000 + 1 (Begin, 1000 Inserts, Commit),
    // 1 Relation, 1 + 1 + 1 (Begin, Insert, Commit)
    assertEquals(totalMessagesBeforeIndexCreation + 3, result.size());

    stream.close();
  }

  // PG converts timestamp according to the local timezone before streaming via logical replication.
  // So we convert the timestamp to local timezone before the string comparison, so that the tests
  // doesn't depend on the machine timezone.
  String convertTimestampToSystemTimezone(String ts) {
    Instant instant = Instant.parse(ts);
    ZoneId zoneId = ZoneId.systemDefault();
    ZonedDateTime zonedDateTime = instant.atZone(zoneId);

    DateTimeFormatter outputFormatter;
    if (zonedDateTime.getOffset().equals(ZoneOffset.UTC)) {
      // For UTC, PG only prints 3 characters (+00) instead of (+00:00). So we handle that
      // separately. See EncodeTimezone in datetime.c for reference.
      outputFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss+00");
    } else {
      outputFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ssxxx");
    }
    return zonedDateTime.format(outputFormatter);
  }

  void testDynamicTableAdditionForAllTablesPublication(boolean usePubRefresh) throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String slotName = "test_dynamic_table_addition_for_all_tables_pub";
    assumeFalse("Transactional DDL only works with implicit pub refresh streams",
        usePubRefresh && txnDdl);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("DROP TABLE IF EXISTS t4");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t2 (a int, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
      getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg')");
      stmt.execute("COMMIT");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t4 (a int, b text)");
    }

    if (usePubRefresh) {
      Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(3, 'mnop')");
      stmt.execute("INSERT INTO t2 VALUES(4, 'qrst')");
      stmt.execute("INSERT INTO t3 values(5, 'uvwx')");
      stmt.execute("INSERT INTO t4 values(6, 'wxyz')");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 6 from first txn and 8 from second txn.
    result.addAll(receiveMessage(stream, 14));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // begin
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        // insert 1
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("abcd")))));
        // insert 2
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("2"),
            new PgOutputMessageTupleColumnValue("defg")))));
        // commit
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));

        // begin
        add(PgOutputBeginMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/22" : "0/B"), txnDdl ? 5 : 3));
        // insert 1
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("3"),
            new PgOutputMessageTupleColumnValue("mnop")))));
        // insert 2
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("4"),
            new PgOutputMessageTupleColumnValue("qrst")))));
        // insert 3
        add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("5"),
            new PgOutputMessageTupleColumnValue("uvwx")))));
        // insert 4
        add(PgOutputRelationMessage.CreateForComparison("public", "t4", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("6"),
            new PgOutputMessageTupleColumnValue("wxyz")))));
        // commit
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/22" : "0/B"),
          LogSequenceNumber.valueOf(txnDdl ? "0/23" : "0/C")));
      }
    };

    assertEquals(expectedResult, result);

    stream.close();
  }

  public void setFlagsForDynamicTablesTest(Map<String, String> tserverFlags,
      Map<String, String> masterFlags, Boolean usePubRefresh, Boolean streamTablesWithoutPrimaryKey)
      throws Exception {
    tserverFlags.put("allowed_preview_flags_csv", "enable_table_rewrite_for_cdcsdk_table");
    tserverFlags.put(
        "ysql_yb_enable_implicit_dynamic_tables_logical_replication",
        "" + !usePubRefresh);
    tserverFlags.put(
        "ysql_yb_cdcsdk_stream_tables_without_primary_key",
        "" + streamTablesWithoutPrimaryKey);
    tserverFlags.put(
        "enable_table_rewrite_for_cdcsdk_table", "true");

    masterFlags.put("allowed_preview_flags_csv", "enable_table_rewrite_for_cdcsdk_table");
    masterFlags.put(
        "ysql_yb_enable_implicit_dynamic_tables_logical_replication",
        "" + !usePubRefresh);
    masterFlags.put(
        "ysql_yb_cdcsdk_stream_tables_without_primary_key",
        "" + streamTablesWithoutPrimaryKey);
    masterFlags.put(
        "enable_table_rewrite_for_cdcsdk_table", "true");

    restartClusterWithFlags(masterFlags, tserverFlags);
  }

  @Test
  public void testDynamicTableAdditionForAllTablesPublicationWithPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        true /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);
    testDynamicTableAdditionForAllTablesPublication(true /* usePubRefresh */);
  }

  @Test
  public void testDynamicTableAdditionForAllTablesPublicationWithoutPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        false /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);
    testDynamicTableAdditionForAllTablesPublication(false /* usePubRefresh */);
  }

  void testDynamicTableAdditionForTablesCreatedBeforeStreamCreation(boolean usePubRefresh)
      throws Exception {
    final boolean txnDdl = !usePubRefresh && isTransactionalDdlEnabled();
    String slotName = "test_dynamic_table_addition_slot_before_stream_creation";
    assumeFalse("Transactional DDL only works with implicit pub refresh streams",
        usePubRefresh && isTransactionalDdlEnabled());
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("DROP TABLE IF EXISTS t4");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t2 (a int, b text)");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t4 (a int, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1, t2");
    }

    Connection conn =
      getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg')");
      stmt.execute("INSERT INTO t3 values(3, 'ghij')");
      stmt.execute("INSERT INTO t4 values(4, 'jklm')");
      stmt.execute("COMMIT");
      stmt.execute("ALTER PUBLICATION pub ADD TABLE t3");
      stmt.execute("ALTER PUBLICATION pub ADD TABLE t4");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    if (usePubRefresh) {
      Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(3, 'mnop')");
      stmt.execute("INSERT INTO t2 VALUES(4, 'qrst')");
      stmt.execute("INSERT INTO t3 values(5, 'uvwx')");
      stmt.execute("INSERT INTO t4 values(6, 'wxyz')");
      stmt.execute("COMMIT");
      stmt.execute("ALTER PUBLICATION pub DROP TABLE t1");
      stmt.execute("ALTER PUBLICATION pub DROP TABLE t2");

      if (usePubRefresh) {
        Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
      }

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(6, 'ijkl')");
      stmt.execute("INSERT INTO t2 VALUES(7, 'lmno')");
      stmt.execute("INSERT INTO t3 values(8, 'opqr')");
      stmt.execute("INSERT INTO t4 values(9, 'rstu')");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // Without pub refresh, ALTER PUBLICATION re-sends RELATION for all tables (matches PG15). With
    // pub refresh, the timer record carries no metadata change, so there are no extra RELATIONs.
    result.addAll(receiveMessage(stream, usePubRefresh ? 18 : 22));

    PgOutputRelationMessage relT1 = PgOutputRelationMessage.CreateForComparison("public", "t1",
        'c', Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
          PgOutputRelationMessageColumn.CreateForComparison("b", 25)));
    PgOutputRelationMessage relT2 = PgOutputRelationMessage.CreateForComparison("public", "t2",
        'c', Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
          PgOutputRelationMessageColumn.CreateForComparison("b", 25)));
    PgOutputRelationMessage relT3 = PgOutputRelationMessage.CreateForComparison("public", "t3",
        'c', Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
          PgOutputRelationMessageColumn.CreateForComparison("b", 25)));
    PgOutputRelationMessage relT4 = PgOutputRelationMessage.CreateForComparison("public", "t4",
        'c', Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
          PgOutputRelationMessageColumn.CreateForComparison("b", 25)));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>();

    // Txn 1.
    expectedResult.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
    expectedResult.add(relT1);
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
          new PgOutputMessageTupleColumnValue("abcd")))));
    expectedResult.add(relT2);
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
          new PgOutputMessageTupleColumnValue("defg")))));
    expectedResult.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));

    // Txn 2.
    expectedResult.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/F" : "0/B"), txnDdl ? 5 : 3));
    if (!usePubRefresh) {
      expectedResult.add(relT1);
    }
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("3"),
          new PgOutputMessageTupleColumnValue("mnop")))));
    if (!usePubRefresh) {
      expectedResult.add(relT2);
    }
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("4"),
          new PgOutputMessageTupleColumnValue("qrst")))));
    expectedResult.add(relT3);
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("5"),
          new PgOutputMessageTupleColumnValue("uvwx")))));
    expectedResult.add(relT4);
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("6"),
          new PgOutputMessageTupleColumnValue("wxyz")))));
    expectedResult.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/F" : "0/B"),
        LogSequenceNumber.valueOf(txnDdl ? "0/10" : "0/C")));

    // Txn 3.
    expectedResult.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/17" : "0/F"), txnDdl ? 8 : 4));
    if (!usePubRefresh) {
      expectedResult.add(relT3);
    }
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("8"),
          new PgOutputMessageTupleColumnValue("opqr")))));
    if (!usePubRefresh) {
      expectedResult.add(relT4);
    }
    expectedResult.add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple(
        (short) 2, Arrays.asList(new PgOutputMessageTupleColumnValue("9"),
          new PgOutputMessageTupleColumnValue("rstu")))));
    expectedResult.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/17" : "0/F"),
        LogSequenceNumber.valueOf(txnDdl ? "0/18" : "0/10")));

    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testDynamicTableAdditionForTablesCreatedBeforeStreamCreationWithPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        true /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);
    testDynamicTableAdditionForTablesCreatedBeforeStreamCreation(true /* usePubRefresh */);
  }

  @Test
  public void testDynamicTableAdditionForTablesCreatedBeforeStreamCreationWithoutPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        false /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);
    testDynamicTableAdditionForTablesCreatedBeforeStreamCreation(false /* usePubRefresh */);
  }

  void testNonPKTablesNeverPolledForStreamCreatedWhenFlagUnset(boolean usePubRefresh)
      throws Exception {
    String slotName = "test_non_pk_tables_never_polled_for_stream_created_when_flag_unset";
    final boolean txnDdl = isTransactionalDdlEnabled();
    assumeFalse("Transactional DDL only works with implicit pub refresh streams",
        usePubRefresh && txnDdl);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("DROP TABLE IF EXISTS t4");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t2 (a int, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg')");
      stmt.execute("COMMIT");
    }

    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      miniCluster.getClient().setFlag(
          tServer, "ysql_yb_cdcsdk_stream_tables_without_primary_key", "true");
    }

    for (HostAndPort master : miniCluster.getMasters().keySet()) {
      miniCluster.getClient().setFlag(
          master, "ysql_yb_cdcsdk_stream_tables_without_primary_key", "true");
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t3 (a int, b text)");
      stmt.execute("CREATE TABLE t4 (a int primary key, b text)");

      if (usePubRefresh) {
        Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
      }

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(3, 'mnop')");
      stmt.execute("INSERT INTO t2 VALUES(4, 'qrst')");
      stmt.execute("INSERT INTO t3 values(5, 'uvwx')");
      stmt.execute("INSERT INTO t4 values(6, 'wxyz')");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 4 from first txn and 5 from second txn.
    result.addAll(receiveMessage(stream, 9));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        // With transactional DDL, DDL records also get LSN values.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/16" : "0/8"), txnDdl ? 5 : 3));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("mnop")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t4", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("6"),
                new PgOutputMessageTupleColumnValue("wxyz")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/16" : "0/8"),
            LogSequenceNumber.valueOf(txnDdl ? "0/17" : "0/9")));
      }
    };

    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testNonPKTablesNeverPolledForStreamCreatedWhenFlagUnsetWithPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        true /* usePubRefresh */, false /* streamTablesWithoutPrimaryKey */);
    testNonPKTablesNeverPolledForStreamCreatedWhenFlagUnset(true /* usePubRefresh */);
  }

  @Test
  public void testNonPKTablesNeverPolledForStreamCreatedWhenFlagUnsetWithoutPubRefresh()
      throws Exception {
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        false /* usePubRefresh */, false /* streamTablesWithoutPrimaryKey */);
    testNonPKTablesNeverPolledForStreamCreatedWhenFlagUnset(false /* usePubRefresh */);
  }

  @Test
  public void replicationConnectionConsumptionWithYboutput() throws Exception {
    testReplicationConnectionConsumption("test_repl_slot_consumption", YB_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void replicationConnectionConsumptionWithPgoutput() throws Exception {
    testReplicationConnectionConsumption("test_repl_slot_consumption", PG_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void replicationSlotBoundToPublicationErrorCases() throws Exception {
    HostAndPort masterLeader = getMasterLeaderAddress();
    setServerFlag(masterLeader, PUBLICATION_SCOPED_SLOTS_FLAG, "false");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test1");
      stmt.execute("DROP PUBLICATION IF EXISTS pub1");
      stmt.execute("DROP PUBLICATION IF EXISTS pub2");
      stmt.execute("CREATE TABLE test1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub1 FOR TABLE test1");
      stmt.execute("CREATE PUBLICATION pub2 FOR TABLE test1");
    }
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();

    // With the flag off, binding a slot to a publication is rejected.
    executeExpectingError(conn,
        "CREATE_REPLICATION_SLOT rs1 LOGICAL yboutput (yb_publication 'pub1')",
        "replication slot cannot be bound to a publication");

    setServerFlag(masterLeader, PUBLICATION_SCOPED_SLOTS_FLAG, "true");

    // The yb_publication option is accepted and the slot is created.
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE_REPLICATION_SLOT rs1 LOGICAL yboutput (yb_publication 'pub1')");
    }
    assertReplicationSlotExists("rs1", true);

    // The option requires a value.
    executeExpectingError(conn, "CREATE_REPLICATION_SLOT rs2 LOGICAL yboutput (yb_publication)",
        "requires a parameter");

    // The option cannot be given more than once.
    executeExpectingError(conn,
        "CREATE_REPLICATION_SLOT rs3 LOGICAL yboutput "
            + "(yb_publication 'pub1', yb_publication 'pub1')",
        "conflicting or redundant options");

    // A slot is bound to exactly one publication: naming two different ones is rejected too.
    executeExpectingError(conn,
        "CREATE_REPLICATION_SLOT rs3 LOGICAL yboutput "
            + "(yb_publication 'pub1', yb_publication 'pub2')",
        "conflicting or redundant options");

    // A comma separated list is not a list of publications but a single publication name.
    executeExpectingError(conn,
        "CREATE_REPLICATION_SLOT rs3 LOGICAL yboutput (yb_publication 'pub1,pub2')",
        "publication \"pub1,pub2\" does not exist");

    // The option combines with other options.
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE_REPLICATION_SLOT rs4 LOGICAL yboutput "
          + "(yb_publication 'pub1', SNAPSHOT 'nothing')");
    }
    assertReplicationSlotExists("rs4", true);

    // Binding to a nonexistent publication fails cleanly.
    executeExpectingError(conn,
        "CREATE_REPLICATION_SLOT rs5 LOGICAL yboutput (yb_publication 'no_pub')",
        "publication \"no_pub\" does not exist");

    // Starting a bound slot with a different publication is rejected, even when that publication's
    // tables are a subset of the bound publication's tables.
    executeExpectingError(conn,
        "START_REPLICATION SLOT rs1 LOGICAL 0/0 "
            + "(\"proto_version\" '1', \"publication_names\" 'pub2')",
        "is bound to publication");

    // Starting a bound slot with multiple publications is rejected too.
    executeExpectingError(conn,
        "START_REPLICATION SLOT rs1 LOGICAL 0/0 "
            + "(\"proto_version\" '1', \"publication_names\" 'pub1,pub2')",
        "is bound to publication");
  }

  private void executeExpectingError(Connection conn, String query, String expectedErrorMessage)
      throws Exception {
    boolean exceptionThrown = false;
    try (Statement stmt = conn.createStatement()) {
      stmt.execute(query);
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }
    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  @Test
  public void replicationConnectionConsumptionWithPublicationBoundSlot() throws Exception {
    restartClusterWithPublicationScopedSlots();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test1");
      stmt.execute("DROP TABLE IF EXISTS test2");
      stmt.execute("CREATE TABLE test1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE test2 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub1 FOR TABLE test1");
      stmt.execute("CREATE PUBLICATION pub_all FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE_REPLICATION_SLOT bound_slot_pub1 LOGICAL yboutput "
          + "(yb_publication 'pub1', SNAPSHOT 'nothing')");
      stmt.execute("CREATE_REPLICATION_SLOT bound_slot_pub_all LOGICAL yboutput "
          + "(yb_publication 'pub_all', SNAPSHOT 'nothing')");
      stmt.execute("CREATE_REPLICATION_SLOT regular_slot LOGICAL yboutput (SNAPSHOT 'nothing')");
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test1 VALUES (1, 'abcd')");
      stmt.execute("INSERT INTO test2 VALUES (1, 'efgh')");
      stmt.execute("INSERT INTO test1 VALUES (2, 'ijkl')");
      stmt.execute("UPDATE test1 SET b = 'updated' WHERE a = 1");
      stmt.execute("UPDATE test2 SET b = 'updated' WHERE a = 1");
    }

    // Each stream serves exactly its publication's changes. The slot bound to pub1 streams only
    // test1's 3 transactions: 3 * (BEGIN, DML, COMMIT) + 1 RELATION = 10 messages.
    PGReplicationStream pub1Stream = conn.unwrap(PGConnection.class)
                                         .getReplicationAPI()
                                         .replicationStream()
                                         .logical()
                                         .withSlotName("bound_slot_pub1")
                                         .withStartPosition(LogSequenceNumber.valueOf(0L))
                                         .withSlotOption("proto_version", 1)
                                         .withSlotOption("publication_names", "pub1")
                                         .start();
    assertPublicationBoundStreamMessages(pub1Stream, 10, 2 /* expectedInserts */,
        1 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1")));

    // The slot bound to the ALL TABLES publication streams both tables' changes: 5 transactions
    // plus 2 RELATION messages = 17 messages.
    Connection conn2 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream pubAllStream = conn2.unwrap(PGConnection.class)
                                           .getReplicationAPI()
                                           .replicationStream()
                                           .logical()
                                           .withSlotName("bound_slot_pub_all")
                                           .withStartPosition(LogSequenceNumber.valueOf(0L))
                                           .withSlotOption("proto_version", 1)
                                           .withSlotOption("publication_names", "pub_all")
                                           .start();
    assertPublicationBoundStreamMessages(pubAllStream, 17, 3 /* expectedInserts */,
        2 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1", "test2")));

    // The regular slot is not bound to any publication, i.e it streams every table of the database.
    // So it streams the same 17 messages.
    Connection conn3 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream regularStream = conn3.unwrap(PGConnection.class)
                                            .getReplicationAPI()
                                            .replicationStream()
                                            .logical()
                                            .withSlotName("regular_slot")
                                            .withStartPosition(LogSequenceNumber.valueOf(0L))
                                            .withSlotOption("proto_version", 1)
                                            .withSlotOption("publication_names", "pub1,pub_all")
                                            .start();
    assertPublicationBoundStreamMessages(regularStream, 17, 3 /* expectedInserts */,
        2 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1", "test2")));

    // A table created now joins the slot bound to the ALL TABLES publication and the regular slot.
    // The master adds it to their streams, and not to the one bound to pub1.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE test3 (a int primary key, b text)");
      stmt.execute("INSERT INTO test3 VALUES (1, 'mnop')");
      stmt.execute("INSERT INTO test1 VALUES (3, 'qrst')");
    }
    // The slot bound to the ALL TABLES publication and the regular slot stream test3's insert (with
    // test3's RELATION message) and test1's: 2 * (BEGIN, INSERT, COMMIT) + 1 RELATION = 7
    // messages. The slot bound to pub1 streams only test1's insert: 3 messages.
    assertPublicationBoundStreamMessages(pubAllStream, 7, 2 /* expectedInserts */,
        0 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1", "test2", "test3")));
    assertPublicationBoundStreamMessages(regularStream, 7, 2 /* expectedInserts */,
        0 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1", "test2", "test3")));
    assertPublicationBoundStreamMessages(pub1Stream, 3, 1 /* expectedInserts */,
        0 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1")));
    pub1Stream.close();
    pubAllStream.close();
    regularStream.close();
  }

  @Test
  public void replicationConnectionConsumptionAfterAlterPublicationAddTable() throws Exception {
    restartClusterWithPublicationScopedSlots();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test1");
      stmt.execute("DROP TABLE IF EXISTS test2");
      stmt.execute("CREATE TABLE test1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE test2 (a int primary key, b text)");
      // The slot starts out covering test1 only, so test2 gets no retention barriers and no
      // cdc_state entries until it joins the publication below.
      stmt.execute("CREATE PUBLICATION pub1 FOR TABLE test1");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE_REPLICATION_SLOT bound_slot_pub1 LOGICAL yboutput "
          + "(yb_publication 'pub1', SNAPSHOT 'nothing')");
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test1 VALUES (1, 'abcd')");
      // Adds test2 to the slot bound to pub1: the master adds it to the stream, sets the
      // retention barriers on its tablets and writes its cdc_state entries, all before this DDL
      // commits. Without that, the insert below would not be streamable.
      stmt.execute("ALTER PUBLICATION pub1 ADD TABLE test2");
      stmt.execute("INSERT INTO test2 VALUES (1, 'efgh')");
    }

    // 2 transactions * (BEGIN, INSERT, COMMIT) + 1 RELATION per table = 8 messages.
    PGReplicationStream stream = conn.unwrap(PGConnection.class)
                                     .getReplicationAPI()
                                     .replicationStream()
                                     .logical()
                                     .withSlotName("bound_slot_pub1")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub1")
                                     .start();
    assertPublicationBoundStreamMessages(stream, 8, 2 /* expectedInserts */,
        0 /* expectedUpdates */, new HashSet<>(Arrays.asList("test1", "test2")));
    stream.close();
  }

  private void assertPublicationBoundStreamMessages(PGReplicationStream stream, int totalMessages,
      int expectedInserts, int expectedUpdates, Set<String> allowedRelationNames) throws Exception {
    List<PgOutputMessage> result = receiveMessage(stream, totalMessages);
    int inserts = 0;
    int updates = 0;
    for (PgOutputMessage message : result) {
      if (message instanceof PgOutputRelationMessage) {
        String relationName = ((PgOutputRelationMessage) message).name;
        assertTrue(String.format("Unexpected relation %s in the stream", relationName),
            allowedRelationNames.contains(relationName));
      } else if (message instanceof PgOutputInsertMessage) {
        inserts++;
      } else if (message instanceof PgOutputUpdateMessage) {
        updates++;
      }
    }
    assertEquals(expectedInserts, inserts);
    assertEquals(expectedUpdates, updates);
  }

  @Test
  public void replicationConnectionConsumptionMultipleBatchesWithYboutput() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    // Set the batch size to a smaller value than the default of 500, so that the test is fast.
    tserverFlags.put("cdcsdk_max_consistent_records", "2");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    testReplicationConnectionConsumption("test_repl_slot_consumption_mul_batches",
                                         YB_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void replicationConnectionConsumptionMultipleBatchesWithPgoutput() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    // Set the batch size to a smaller value than the default of 500, so that the test is fast.
    tserverFlags.put("cdcsdk_max_consistent_records", "2");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    testReplicationConnectionConsumption("test_repl_slot_consumption_mul_batches",
                                         PG_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void replicationConnectionConsumptionAllDataTypesWithYbOutput() throws Exception {
    replicationConnectionConsumptionAllDataTypes(YB_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void replicationConnectionConsumptionAllDataTypesWithPgOutput() throws Exception {
    replicationConnectionConsumptionAllDataTypes(PG_OUTPUT_PLUGIN_NAME);
  }

  void replicationConnectionConsumptionAllDataTypes(String pluginName) throws Exception {
    String create_stmt = "CREATE TABLE test_table ( "
        + "a INT PRIMARY KEY, "
        + "col_bit BIT(6), "
        + "col_boolean BOOLEAN, "
        + "col_box BOX, "
        + "col_bytea BYTEA, "
        + "col_cidr CIDR, "
        + "col_circle CIRCLE, "
        + "col_date DATE, "
        + "col_float FLOAT, "
        + "col_double DOUBLE PRECISION, "
        + "col_inet INET, "
        + "col_int INT, "
        + "col_json JSON, "
        + "col_jsonb JSONB, "
        + "col_line LINE, "
        + "col_lseg LSEG, "
        + "col_macaddr8 MACADDR8, "
        + "col_macaddr MACADDR, "
        + "col_money MONEY, "
        + "col_numeric NUMERIC, "
        + "col_path PATH, "
        + "col_point POINT, "
        + "col_polygon POLYGON, "
        + "col_text TEXT, "
        + "col_time TIME, "
        + "col_timestamp TIMESTAMP, "
        + "col_timetz TIMETZ, "
        + "col_uuid UUID, "
        + "col_varbit VARBIT(10), "
        + "col_timestamptz TIMESTAMPTZ, "
        + "col_int4range INT4RANGE, "
        + "col_int8range INT8RANGE, "
        + "col_tsrange TSRANGE, "
        + "col_tstzrange TSTZRANGE, "
        + "col_daterange DATERANGE, "
        + "col_hstore HSTORE, "
        + "col_discount coupon_discount_type, "
        +" col_discount_array coupon_discount_type[])";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION IF NOT EXISTS hstore;");
      stmt.execute("CREATE TYPE coupon_discount_type AS ENUM ('FIXED', 'PERCENTAGE');");
      stmt.execute(create_stmt);
      if (pluginName.equals(PG_OUTPUT_PLUGIN_NAME)) {
        stmt.execute("ALTER TABLE test_table REPLICA IDENTITY DEFAULT");
      }
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(
        replConnection, "test_slot_repl_conn_all_data_types", pluginName);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES ("
          + "1, B'110110', TRUE, '((0,0),(1,1))', E'\\\\x012345', '127.0.0.1', '((0,0),1)', "
          + "'2024-02-01', 1.201, 3.14, '127.0.0.1', 42, "
          + "'{\"key\": \"value\"}', '{\"key\": \"value\"}', "
          + "'{1,2,3}', '((0,0),(1,1))', '00:11:22:33:44:55:66:77', '00:11:22:33:44:55', 100.50, "
          + "123.456, '((0,0),(1,1))', '(0,0)', '((0,0),(1,1))', 'Sample Text', '12:34:56', "
          + "'2024-02-01 12:34:56', '2024-02-01 12:34:56+00:00', "
          + "'550e8400-e29b-41d4-a716-446655440000', B'101010', '2024-02-01 12:34:56+00:00', "
          + "'[1,10)', '[100,1000)', '[2024-01-01, 2024-12-31)', "
          + "'[2024-01-01 00:00:00+00:00, 2024-12-31 15:59:59+00:00)', "
          + "'[2024-01-01, 2024-12-31)','key1 => value1, key2 => value2'::hstore, 'FIXED', "
          + "array['FIXED', 'PERCENTAGE']::coupon_discount_type[]);");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_slot_repl_conn_all_data_types")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 1 Relation, begin, type, insert and commit record.
    result.addAll(receiveMessage(stream, 7));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputTypeMessage.CreateForComparison("public", "hstore"));
        add(PgOutputTypeMessage.CreateForComparison("public", "coupon_discount_type"));
        add(PgOutputTypeMessage.CreateForComparison("public", "_coupon_discount_type"));
        if (pluginName.equals(YB_OUTPUT_PLUGIN_NAME)) {
          add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("col_bit", 1560),
              PgOutputRelationMessageColumn.CreateForComparison("col_boolean", 16),
              PgOutputRelationMessageColumn.CreateForComparison("col_box", 603),
              PgOutputRelationMessageColumn.CreateForComparison("col_bytea", 17),
              PgOutputRelationMessageColumn.CreateForComparison("col_cidr", 650),
              PgOutputRelationMessageColumn.CreateForComparison("col_circle", 718),
              PgOutputRelationMessageColumn.CreateForComparison("col_date", 1082),
              PgOutputRelationMessageColumn.CreateForComparison("col_float", 701),
              PgOutputRelationMessageColumn.CreateForComparison("col_double", 701),
              PgOutputRelationMessageColumn.CreateForComparison("col_inet", 869),
              PgOutputRelationMessageColumn.CreateForComparison("col_int", 23),
              PgOutputRelationMessageColumn.CreateForComparison("col_json", 114),
              PgOutputRelationMessageColumn.CreateForComparison("col_jsonb", 3802),
              PgOutputRelationMessageColumn.CreateForComparison("col_line", 628),
              PgOutputRelationMessageColumn.CreateForComparison("col_lseg", 601),
              PgOutputRelationMessageColumn.CreateForComparison("col_macaddr8", 774),
              PgOutputRelationMessageColumn.CreateForComparison("col_macaddr", 829),
              PgOutputRelationMessageColumn.CreateForComparison("col_money", 790),
              PgOutputRelationMessageColumn.CreateForComparison("col_numeric", 1700),
              PgOutputRelationMessageColumn.CreateForComparison("col_path", 602),
              PgOutputRelationMessageColumn.CreateForComparison("col_point", 600),
              PgOutputRelationMessageColumn.CreateForComparison("col_polygon", 604),
              PgOutputRelationMessageColumn.CreateForComparison("col_text", 25),
              PgOutputRelationMessageColumn.CreateForComparison("col_time", 1083),
              PgOutputRelationMessageColumn.CreateForComparison("col_timestamp", 1114),
              PgOutputRelationMessageColumn.CreateForComparison("col_timetz", 1266),
              PgOutputRelationMessageColumn.CreateForComparison("col_uuid", 2950),
              PgOutputRelationMessageColumn.CreateForComparison("col_varbit", 1562),
              PgOutputRelationMessageColumn.CreateForComparison("col_timestamptz", 1184),
              PgOutputRelationMessageColumn.CreateForComparison("col_int4range", 3904),
              PgOutputRelationMessageColumn.CreateForComparison("col_int8range", 3926),
              PgOutputRelationMessageColumn.CreateForComparison("col_tsrange", 3908),
              PgOutputRelationMessageColumn.CreateForComparison("col_tstzrange", 3910),
              PgOutputRelationMessageColumn.CreateForComparison("col_daterange", 3912),
              // The Oids for columns below are not fixed. Changing the order of creation of
              // objects (extensions, tables etc.) in the test will change these Oids. Hence,
              // skip comparing the Oids of these types.
              PgOutputRelationMessageColumn.CreateForComparison("col_hstore"),
              PgOutputRelationMessageColumn.CreateForComparison("col_discount"),
              PgOutputRelationMessageColumn.CreateForComparison("col_discount_array"))));
        } else {
          // The replica identity for test_table in case of pgoutput is DEFAULT.
          add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'd',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("col_bit", 1560),
              PgOutputRelationMessageColumn.CreateForComparison("col_boolean", 16),
              PgOutputRelationMessageColumn.CreateForComparison("col_box", 603),
              PgOutputRelationMessageColumn.CreateForComparison("col_bytea", 17),
              PgOutputRelationMessageColumn.CreateForComparison("col_cidr", 650),
              PgOutputRelationMessageColumn.CreateForComparison("col_circle", 718),
              PgOutputRelationMessageColumn.CreateForComparison("col_date", 1082),
              PgOutputRelationMessageColumn.CreateForComparison("col_float", 701),
              PgOutputRelationMessageColumn.CreateForComparison("col_double", 701),
              PgOutputRelationMessageColumn.CreateForComparison("col_inet", 869),
              PgOutputRelationMessageColumn.CreateForComparison("col_int", 23),
              PgOutputRelationMessageColumn.CreateForComparison("col_json", 114),
              PgOutputRelationMessageColumn.CreateForComparison("col_jsonb", 3802),
              PgOutputRelationMessageColumn.CreateForComparison("col_line", 628),
              PgOutputRelationMessageColumn.CreateForComparison("col_lseg", 601),
              PgOutputRelationMessageColumn.CreateForComparison("col_macaddr8", 774),
              PgOutputRelationMessageColumn.CreateForComparison("col_macaddr", 829),
              PgOutputRelationMessageColumn.CreateForComparison("col_money", 790),
              PgOutputRelationMessageColumn.CreateForComparison("col_numeric", 1700),
              PgOutputRelationMessageColumn.CreateForComparison("col_path", 602),
              PgOutputRelationMessageColumn.CreateForComparison("col_point", 600),
              PgOutputRelationMessageColumn.CreateForComparison("col_polygon", 604),
              PgOutputRelationMessageColumn.CreateForComparison("col_text", 25),
              PgOutputRelationMessageColumn.CreateForComparison("col_time", 1083),
              PgOutputRelationMessageColumn.CreateForComparison("col_timestamp", 1114),
              PgOutputRelationMessageColumn.CreateForComparison("col_timetz", 1266),
              PgOutputRelationMessageColumn.CreateForComparison("col_uuid", 2950),
              PgOutputRelationMessageColumn.CreateForComparison("col_varbit", 1562),
              PgOutputRelationMessageColumn.CreateForComparison("col_timestamptz", 1184),
              PgOutputRelationMessageColumn.CreateForComparison("col_int4range", 3904),
              PgOutputRelationMessageColumn.CreateForComparison("col_int8range", 3926),
              PgOutputRelationMessageColumn.CreateForComparison("col_tsrange", 3908),
              PgOutputRelationMessageColumn.CreateForComparison("col_tstzrange", 3910),
              PgOutputRelationMessageColumn.CreateForComparison("col_daterange", 3912),
              // The Oids for columns below are not fixed. Changing the order of creation of
              // objects (extensions, tables etc.) in the test will change these Oids. Hence,
              // skip comparing the Oids of these types.
              PgOutputRelationMessageColumn.CreateForComparison("col_hstore"),
              PgOutputRelationMessageColumn.CreateForComparison("col_discount"),
              PgOutputRelationMessageColumn.CreateForComparison("col_discount_array"))));
        }
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 38,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("110110"),
                new PgOutputMessageTupleColumnValue("t"),
                new PgOutputMessageTupleColumnValue("(1,1),(0,0)"),
                new PgOutputMessageTupleColumnValue("\\x012345"),
                new PgOutputMessageTupleColumnValue("127.0.0.1/32"),
                new PgOutputMessageTupleColumnValue("<(0,0),1>"),
                new PgOutputMessageTupleColumnValue("2024-02-01"),
                new PgOutputMessageTupleColumnValue("1.201"),
                new PgOutputMessageTupleColumnValue("3.14"),
                new PgOutputMessageTupleColumnValue("127.0.0.1"),
                new PgOutputMessageTupleColumnValue("42"),
                new PgOutputMessageTupleColumnValue("{\"key\": \"value\"}"),
                new PgOutputMessageTupleColumnValue("{\"key\": \"value\"}"),
                new PgOutputMessageTupleColumnValue("{1,2,3}"),
                new PgOutputMessageTupleColumnValue("[(0,0),(1,1)]"),
                new PgOutputMessageTupleColumnValue("00:11:22:33:44:55:66:77"),
                new PgOutputMessageTupleColumnValue("00:11:22:33:44:55"),
                new PgOutputMessageTupleColumnValue("$100.50"),
                new PgOutputMessageTupleColumnValue("123.456"),
                new PgOutputMessageTupleColumnValue("((0,0),(1,1))"),
                new PgOutputMessageTupleColumnValue("(0,0)"),
                new PgOutputMessageTupleColumnValue("((0,0),(1,1))"),
                new PgOutputMessageTupleColumnValue("Sample Text"),
                new PgOutputMessageTupleColumnValue("12:34:56"),
                new PgOutputMessageTupleColumnValue("2024-02-01 12:34:56"),
                new PgOutputMessageTupleColumnValue("12:34:56+00"),
                new PgOutputMessageTupleColumnValue("550e8400-e29b-41d4-a716-446655440000"),
                new PgOutputMessageTupleColumnValue("101010"),
                new PgOutputMessageTupleColumnValue(
                    convertTimestampToSystemTimezone("2024-02-01T12:34:56.00Z")),
                new PgOutputMessageTupleColumnValue("[1,10)"),
                new PgOutputMessageTupleColumnValue("[100,1000)"),
                new PgOutputMessageTupleColumnValue(
                    "[\"2024-01-01 00:00:00\",\"2024-12-31 00:00:00\")"),
                new PgOutputMessageTupleColumnValue(String.format("[\"%s\",\"%s\")",
                    convertTimestampToSystemTimezone("2024-01-01T00:00:00.00Z"),
                    convertTimestampToSystemTimezone("2024-12-31T15:59:59.00Z"))),
                new PgOutputMessageTupleColumnValue("[2024-01-01,2024-12-31)"),
                new PgOutputMessageTupleColumnValue("\"key1\"=>\"value1\", \"key2\"=>\"value2\""),
                new PgOutputMessageTupleColumnValue("FIXED"),
                new PgOutputMessageTupleColumnValue("{FIXED,PERCENTAGE}")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void consumptionOnSubsetOfColocatedTables() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    // Set the batch size to a smaller value than the default of 500, so that the
    // test is fast.
    tserverFlags.put("cdcsdk_max_consistent_records", "2");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);
    String slotName = "test_slot";

    try (Statement stmt = connection.createStatement()) {
      stmt.executeUpdate("CREATE DATABASE col_db WITH colocation = true");
    }

    Connection conn = getConnectionBuilder().withDatabase("col_db").connect();
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY, name TEXT) WITH (COLOCATED = true);");
      stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY, name TEXT) WITH (COLOCATED = true);");
      stmt.execute("CREATE TABLE t3 (id INT PRIMARY KEY, name TEXT) WITH (COLOCATED = true);");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1, t2");
      // Close statement.
      stmt.close();
    }
    conn.close();

    Connection conn2 =
        getConnectionBuilder().withDatabase("col_db").withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn2.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = conn2.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abc')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'def')");
      stmt.execute("INSERT INTO t3 VALUES(3, 'hij')");
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(4, 'klm')");
      stmt.execute("INSERT INTO t2 VALUES(5, 'nop')");
      stmt.execute("INSERT INTO t3 VALUES(6, 'qrs')");
      stmt.execute("COMMIT");
      stmt.close();
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 2 Relation (t1 & t2) + 3 records/txn (B+I+C) * 2 txns (performed on t1 & t2
    // respectively) + 4 records/txn (B+I1+I2+C) * 1 multi-shard txn.
    // Note that empty transactions are skipped by pgoutput.
    result.addAll(receiveMessage(stream, 12));
    for (PgOutputMessage res : result) {
      LOG.info("Row = {}", res);
    }

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
                PgOutputRelationMessageColumn.CreateForComparison("name", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
                PgOutputRelationMessageColumn.CreateForComparison("name", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("def")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/F"), 5));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("klm")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("5"),
                new PgOutputMessageTupleColumnValue("nop")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/F"), LogSequenceNumber.valueOf("0/10")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
    conn2.close();
  }

  @Test
  public void replicationConnectionConsumptionDisabled() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put("ysql_yb_enable_replication_slot_consumption", "false");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    replConnection.createReplicationSlot()
        .logical()
        .withSlotName("test_slot_repl_conn_disabled")
        .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
        .make();

    String expectedErrorMessage = "ERROR: StartReplication is unavailable";

    boolean exceptionThrown = false;
    try {
      replConnection.replicationStream()
          .logical()
          .withSlotName("test_slot_repl_conn_disabled")
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .withSlotOption("proto_version", 1)
          .withSlotOption("publication_names", "pub")
          .start();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  // ReplicationSlotAcquire() scans the local slot array. The tserver gflag
  // bounds that scan. The master keeps its default, so both slots can be
  // created. The hint names the gflag and the GUC.
  @Test
  public void replicationSlotAcquireFailsWhenLocalArrayIsFull() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put("max_replication_slots", "1");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_slot_limit (a int primary key, b text)");
      stmt.execute("SELECT pg_create_logical_replication_slot('slot_limit_1', 'test_decoding')");
      stmt.execute("SELECT pg_create_logical_replication_slot('slot_limit_2', 'test_decoding')");
    }

    Connection conn1 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection repl1 = conn1.unwrap(PGConnection.class).getReplicationAPI();
    PGReplicationStream stream1 = repl1.replicationStream()
        .logical()
        .withSlotName("slot_limit_1")
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    Connection conn2 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection repl2 = conn2.unwrap(PGConnection.class).getReplicationAPI();

    String expectedError = "all replication slots are in use";
    String expectedHint = "Free one or increase gflag \"--max_replication_slots\" " +
                          "on master and tserver.";

    boolean exceptionThrown = false;
    try {
      repl2.replicationStream()
          .logical()
          .withSlotName("slot_limit_2")
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .start();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (e.getMessage().contains(expectedError) && e.getMessage().contains(expectedHint)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format(
            "Unexpected Error Message. Got: '%s', Expected to contain: '%s' and '%s'",
            e.getMessage(), expectedError, expectedHint));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);

    stream1.close();
    conn1.close();
    conn2.close();
  }

  @Test
  public void replicationConnectionConsumptionAttributeDroppedRecreated() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");

      stmt.execute("ALTER TABLE t1 DROP COLUMN b");
      stmt.execute("ALTER TABLE t1 ADD COLUMN b int");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(
        replConnection, "test_slot_repl_conn_attribute_dropped", YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 1)");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_slot_repl_conn_attribute_dropped")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 1 Relation, begin, insert and commit record.
    result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testInnerLSNValues() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    String slotName = "test_inner_lsn_values";
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    // The LSN of the BEGIN record is the LSN value of the first operation within the transaction.
    receiveMessage(stream, 1);
    assertEquals(LogSequenceNumber.valueOf(3L), stream.getLastReceiveLSN());

    // RELATION records don't have an LSN.
    receiveMessage(stream, 1);
    assertEquals(LogSequenceNumber.valueOf(0L), stream.getLastReceiveLSN());

    // INSERT record.
    receiveMessage(stream, 1);
    assertEquals(LogSequenceNumber.valueOf(3L), stream.getLastReceiveLSN());

    // The LSN of the COMMIT record is the end_lsn i.e. commit_lsn + 1. This points to the next
    // record after the transaction.
    receiveMessage(stream, 1);
    assertEquals(LogSequenceNumber.valueOf(5L), stream.getLastReceiveLSN());

    stream.close();
  }

  private LogSequenceNumber getRestartLSN(Connection connection, String slotName) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format(
          "select restart_lsn from pg_replication_slots where slot_name = '%s'", slotName));
      assertTrue(res.next());
      String value = res.getString("restart_lsn");
      return LogSequenceNumber.valueOf(value);
    }
  }

  private void waitForRestartLSN(Connection connection, String slotName, long expectedLSN)
      throws Exception {
    LOG.info("Waiting for restart LSN to become {}", expectedLSN);
    TestUtils.waitFor(() -> {
      LogSequenceNumber restartLSN = getRestartLSN(connection, slotName);
      LOG.info("The actual restartLSN {}", restartLSN);
      return restartLSN.asLong() == expectedLSN;
    }, 10000);
    LOG.info("Done waiting for restart LSN to become {}", expectedLSN);
  }

  @Test
  public void testReplicationConnectionUpdateRestartLSN() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_update_restart_lsn";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("COMMIT");

      stmt.execute("INSERT INTO test VALUES(3, 'xyz')");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(4, 'pqr')");
      stmt.execute("INSERT INTO test VALUES(5, 'ijk')");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(6, 'lmn')");
      stmt.execute("INSERT INTO test VALUES(7, 'opq')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // Get the first 3 messages (BEGIN, RELATION, 1st INSERT).
    result.addAll(receiveMessage(stream, 3));

    List<Long> expectedRestartLSNs = new ArrayList<Long>() {
      {
        add(1L); // snapshot lsn, streaming starts from 2.
        add(5L); // commit_lsn of transaction 1.
        add(8L); // commit_lsn of transaction 2.
        add(12L); // commit_lsn of transaction 3.
        add(16L); // commit_lsn of transaction 4.
      }
    };

    // The restart LSN is 1 because:
    // 1. We haven't consumed the whole of the first transaction.
    // 2. There is no previous transaction which has been fully consumed.
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(0));

    // Get the 2nd INSERT message.
    result.addAll(receiveMessage(stream, 1));

    // The restart LSN is 1 because:
    // 1. We haven't consumed the whole of the first transaction (commit is pending).
    // 2. There is no previous transaction which has been fully consumed.
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(0));

    // Get the COMMIT message.
    result.addAll(receiveMessage(stream, 1));

    // Now that we have consumed the complete transaction 1, the restart_lsn should be the
    // commit_lsn of the commit record which is 5 (LSN values start from 2 and there are 4 records
    // (begin, 2 inserts and commit)).
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(1));

    // Read the second transaction completely (BEGIN, INSERT, COMMIT) and now the restart_lsn should
    // be 8 which is the commit_lsn of the second transaction.
    result.addAll(receiveMessage(stream, 3));
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(2));

    // Receive the next transactions completely and the next one after that partially (one insert
    // out of the two).
    result.addAll(receiveMessage(stream, 6));

    // The restart_lsn value should be the commit_lsn of the fully flushed transaction i.e. 12.
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(3));

    // Receive the two remaining records of the last transaction (insert and commit). Post that, the
    // restart_lsn should be the commit_lsn of the last transaction i.e. 16.
    result.addAll(receiveMessage(stream, 2));
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, expectedRestartLSNs.get(4));

    stream.close();
  }

  private LogSequenceNumber getConfirmedFlushLSN(Connection connection, String slotName)
      throws Exception {
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format(
          "select confirmed_flush_lsn from pg_replication_slots where slot_name = '%s'", slotName));
      assertTrue(res.next());
      return LogSequenceNumber.valueOf(res.getString("confirmed_flush_lsn"));
    }
  }

  @Test
  public void testRestartLSNAdvancesForFilteredTransactions() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_filtered_transactions_ack";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("INSERT INTO test VALUES(3, 'xyz')");
    }

    // Streaming starts at LSN 2 and we have 3 txns with one insert each. Start with
    // a large start_lsn (100) that so that all three transactions are dropped by
    // the decoder and nothing is streamed to the client.
    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(100L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    // The stream is deliberately not read from: the client sends no feedback at all, so the
    // restart LSN can only advance past the dropped transactions if the walsender acknowledges
    // them itself. Without that it stays at the snapshot LSN (1).
    waitForRestartLSN(connection, slotName, 10L);
    assertEquals(LogSequenceNumber.valueOf(10L), getConfirmedFlushLSN(connection, slotName));

    stream.close();
  }

  @Test
  public void testReplicationConnectionUpdateRestartLSNWithRestarts() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_update_restart_lsn_with_restarts";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("COMMIT");

      stmt.execute("INSERT INTO test VALUES(3, 'xyz')");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(4, 'pqr')");
      stmt.execute("INSERT INTO test VALUES(5, 'ijk')");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(6, 'lmn')");
      stmt.execute("INSERT INTO test VALUES(7, 'opq')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    // Consume the following changes:
    // 1. Transaction 1 completely: 5 records (BEGIN, RELATION, INSERT, INSERT, COMMIT)
    // 2. Transaction 2 completely: 3 records (BEGIN, INSERT, COMMIT)
    // 3. Transaction 3 partially: 2 records (BEGIN, INSERT). 2 more records pending.
    receiveMessage(stream, 10);

    // Set the confirmed_flush to 7 which is the LSN of the INSERT record of transaction 2 above.
    // Since the restart_lsn is set to the commit_lsn of the last fully flushed transaction, the
    // restart_lsn is set to 5 which is the commit_lsn of transaction 1.
    stream.setFlushedLSN(LogSequenceNumber.valueOf(7L));
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, 5L);

    // Close this stream and the connection.
    stream.close();
    conn.close();

    Connection conn2 =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection2 = conn2.unwrap(PGConnection.class).getReplicationAPI();

    stream = replConnection2.replicationStream()
                 .logical()
                 .withSlotName(slotName)
                 // The start position will be fetched from the restart_lsn persisted.
                 .withStartPosition(LogSequenceNumber.valueOf(0L))
                 .withSlotOption("proto_version", 1)
                 .withSlotOption("publication_names", "pub")
                 .start();

    // Streaming should start from transaction 2 onwards as the restart_lsn is 5.
    // Transaction 2 - 4 records (BEGIN, RELATION, INSERT, COMMIT)
    // Transaction 3 - 4 records (BEGIN, INSERT, INSERT, COMMIT)
    // Transaction 4 - 4 records (BEGIN, INSERT, INSERT, COMMIT)
    //
    // Note that RELATION gets sent again after restart.
    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 12));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/8"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("xyz")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/8"), LogSequenceNumber.valueOf("0/9")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/C"), 4));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("pqr")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("5"),
                new PgOutputMessageTupleColumnValue("ijk")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/C"), LogSequenceNumber.valueOf("0/D")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/10"), 5));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("6"),
                new PgOutputMessageTupleColumnValue("lmn")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("7"),
                new PgOutputMessageTupleColumnValue("opq")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/10"), LogSequenceNumber.valueOf("0/11")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testStartLsnValues() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_start_lsn_values";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("COMMIT");

      stmt.execute("INSERT INTO test VALUES(3, 'xyz')");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(4, 'pqr')");
      stmt.execute("INSERT INTO test VALUES(5, 'ijk')");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(6, 'lmn')");
      stmt.execute("INSERT INTO test VALUES(7, 'opq')");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(8, 'rst')");
      stmt.execute("INSERT INTO test VALUES(9, 'uvw')");
      stmt.execute("COMMIT");
    }

    // Start streaming with LSN "0/3" which is midway in the first transaction. So we should still
    // receive all the contents of the first transaction.
    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(3L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    // Consume transaction 1 completely: 5 records (BEGIN, RELATION, INSERT, INSERT, COMMIT)
    List<PgOutputMessage> firstPoll = new ArrayList<PgOutputMessage>();
    firstPoll.addAll(receiveMessage(stream, 5));

    stream.close();
    conn.close();

    Connection conn2 =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection2 = conn2.unwrap(PGConnection.class).getReplicationAPI();

    stream = replConnection2.replicationStream()
                 .logical()
                 .withSlotName(slotName)
                 // Ask for streaming to start from "0/7" which is in the middle of transaction 2,
                 // so we should start receiving from the start of the transaction 2.
                 .withStartPosition(LogSequenceNumber.valueOf(7L))
                 .withSlotOption("proto_version", 1)
                 .withSlotOption("publication_names", "pub")
                 .start();

    // Streaming should start from transaction 2 onwards as we have asked to receive from lsn 7
    // onwards.
    //
    // Transaction 2 - 4 records (BEGIN, RELATION, INSERT, COMMIT)
    // Transaction 3 - 4 records (BEGIN, INSERT, INSERT, COMMIT)
    //
    // Note that RELATION gets sent again after restart.
    List<PgOutputMessage> secondPoll = new ArrayList<PgOutputMessage>();
    secondPoll.addAll(receiveMessage(stream, 8));

    stream.close();
    conn2.close();

    Connection conn3 =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection3 = conn3.unwrap(PGConnection.class).getReplicationAPI();

    stream = replConnection3.replicationStream()
                 .logical()
                 .withSlotName(slotName)
                 // Ask for streaming to start from "13L" which is at the start of the txn 4.
                 .withStartPosition(LogSequenceNumber.valueOf(13L))
                 .withSlotOption("proto_version", 1)
                 .withSlotOption("publication_names", "pub")
                 .start();

    // Transaction 4 - 5 records (BEGIN, RELATION, INSERT, INSERT, COMMIT)
    List<PgOutputMessage> thirdPoll = new ArrayList<PgOutputMessage>();
    thirdPoll.addAll(receiveMessage(stream, 5));

    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    stream.close();

    Connection conn4 =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection4 = conn4.unwrap(PGConnection.class).getReplicationAPI();

    stream = replConnection4.replicationStream()
                 .logical()
                 .withSlotName(slotName)
                 // Ask for streaming to start from "0L" to replicate scenario where start_lsn <
                 // confirmed_flush. The confirmed_flush takes precedence in these cases.
                 .withStartPosition(LogSequenceNumber.valueOf(0L))
                 .withSlotOption("proto_version", 1)
                 .withSlotOption("publication_names", "pub")
                 .start();

    // Transaction 5 - 5 records (BEGIN, RELATION, INSERT, INSERT, COMMIT)
    // Everything has been confirmed to be flushed.
    List<PgOutputMessage> fourthPoll = new ArrayList<PgOutputMessage>();
    fourthPoll.addAll(receiveMessage(stream, 5));

    List<PgOutputMessage> expectedFirstPoll = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));
      }
    };
    assertEquals(expectedFirstPoll, firstPoll);

    List<PgOutputMessage> expectedSecondPoll = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/8"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("xyz")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/8"), LogSequenceNumber.valueOf("0/9")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/C"), 4));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("pqr")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("5"),
                new PgOutputMessageTupleColumnValue("ijk")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/C"), LogSequenceNumber.valueOf("0/D")));
      }
    };
    assertEquals(expectedSecondPoll, secondPoll);

    List<PgOutputMessage> expectedThirdPoll = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/10"), 5));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("6"),
                new PgOutputMessageTupleColumnValue("lmn")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("7"),
                new PgOutputMessageTupleColumnValue("opq")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/10"), LogSequenceNumber.valueOf("0/11")));
      }
    };
    assertEquals(expectedThirdPoll, thirdPoll);

    List<PgOutputMessage> expectedFourthPoll = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/14"), 6));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("8"),
                new PgOutputMessageTupleColumnValue("rst")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("9"),
                new PgOutputMessageTupleColumnValue("uvw")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/14"), LogSequenceNumber.valueOf("0/15")));
      }
    };
    assertEquals(expectedFourthPoll, fourthPoll);

    stream.close();
    conn3.close();
  }

  @Test
  public void testWalsenderGracefulShutdownWithCDCServiceError() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put("TEST_cdc_force_destroy_virtual_wal_failure", "true");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    String slotName = "test_repl_slot_graceful_shutdown";
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test VALUES(1, 'xyz')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    // BEGIN, RELATION, INSERT, COMMIT.
    receiveMessage(stream, 4);

    // This should trigger shutdown which will trigger Walsender to destroy the virtual wal where we
    // have forced a failure.
    stream.close();
  }

  @Test
  public void testWithDDLs() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text)");
      stmt.execute("CREATE TABLE test_2 (a int primary key, b bool)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_with_ddls";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("INSERT INTO test_2 VALUES(1, 't')");
      stmt.execute("COMMIT");

      stmt.execute("ALTER TABLE test DROP COLUMN b");
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(4)");
      stmt.execute("INSERT INTO test_2 VALUES(100, 'f')");
      stmt.execute("COMMIT");

      stmt.execute("ALTER TABLE test_2 DROP COLUMN b");
      stmt.execute("INSERT INTO test_2 VALUES(2)");

      stmt.execute("ALTER TABLE test ADD COLUMN b int");
      stmt.execute("INSERT INTO test VALUES(5, 5)");
      stmt.execute("INSERT INTO test VALUES(6, 6)");

      stmt.execute("ALTER TABLE test ADD COLUMN c int");
      stmt.execute("ALTER TABLE test ADD COLUMN d int");
      stmt.execute("ALTER TABLE test_2 ADD COLUMN c int");

      stmt.execute("INSERT INTO test_2 VALUES(3, 3)");
      stmt.execute("INSERT INTO test VALUES(7, 7, 7, 7)");
      stmt.execute("INSERT INTO test VALUES(8, 8, 8, 8)");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 34));


    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // In the first transaction that gets streamed, we got RELATION messages for both since they
        // are being streamed for the first time.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/6"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 16))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("t")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/6"), LogSequenceNumber.valueOf("0/7")));

        // We get the RELATION for test because a DDL happened on it. We don't get it for test_2
        // because of no DDL.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/A"), txnDdl ? 4 : 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 1,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("100"),
                new PgOutputMessageTupleColumnValue("f")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/A"),
            LogSequenceNumber.valueOf(txnDdl ? "0/E" : "0/B")));

        // We get a relation message of test_2 due to the DDL (DROP COLUMN b)
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/13" : "0/D"), txnDdl ? 6 : 4));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 1,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/13" : "0/D"),
            LogSequenceNumber.valueOf(txnDdl ? "0/14" : "0/E")));

        // We get a relation message of test due to the DDL (ADD COLUMN b int)
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1A" : "0/10"), txnDdl ? 8 : 5));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(
                PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("5"),
                new PgOutputMessageTupleColumnValue("5")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1A" : "0/10"),
            LogSequenceNumber.valueOf(txnDdl ? "0/1B" : "0/11")));

        // No DDLs done, so no relation messages expected.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1D" : "0/13"), txnDdl ? 9 : 6));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("6"),
                new PgOutputMessageTupleColumnValue("6")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1D" : "0/13"),
            LogSequenceNumber.valueOf(txnDdl ? "0/1E" : "0/14")));

        // We did two DDLs on test and one DDL on test_2. We get the RELATION message of test_2 here
        // since the transaction only touches test_2.
        // The RELATION message for test will be sent with the first DML on it which is the next
        // transaction.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/2C" : "0/16"), txnDdl ? 13 : 7));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_2", 'c',
            Arrays.asList(
                PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("c", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("3")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/2C" : "0/16"),
            LogSequenceNumber.valueOf(txnDdl ? "0/2D" : "0/17")));

        // Transaction that has the first DML after the two DDL operations on table 'test'.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/2F" : "0/19"), txnDdl ? 14 : 8));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(
                PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23),
                PgOutputRelationMessageColumn.CreateForComparison("c", 23),
                PgOutputRelationMessageColumn.CreateForComparison("d", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 4,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("7"),
                new PgOutputMessageTupleColumnValue("7"),
                new PgOutputMessageTupleColumnValue("7"),
                new PgOutputMessageTupleColumnValue("7")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/2F" : "0/19"),
            LogSequenceNumber.valueOf(txnDdl ? "0/30" : "0/1A")));

        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/32" : "0/1C"), txnDdl ? 15 : 9));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 4,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("8"),
                new PgOutputMessageTupleColumnValue("8"),
                new PgOutputMessageTupleColumnValue("8"),
                new PgOutputMessageTupleColumnValue("8")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/32" : "0/1C"),
            LogSequenceNumber.valueOf(txnDdl ? "0/33" : "0/1D")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  // The reorder buffer spills transactions that exceed the configured memory limit. The UPDATEs
  // omit a column under REPLICA IDENTITY CHANGE, so this also checks that the omitted-column
  // information survives the spill to disk and the restore.
  @Test
  public void testReplicationWithSpilledTransaction() throws Exception {
    // Set the reorder buffer memory limit low enough that this transaction spills.
    // The 5000 inserted rows are expected to exceed 512 KB in the reorder buffer.
    final String defaultMemoryLimitKb = "4096";
    final String memoryLimitKb = "512";
    Set<HostAndPort> tServers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tServer : tServers) {
      setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb", memoryLimitKb);
    }

    try {
      try (Statement stmt = connection.createStatement()) {
        stmt.execute("DROP TABLE IF EXISTS t1");
        stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");
        // CHANGE is the default replica identity but we explicitly set it here so that don't need
        // to update this test in case we change the default.
        stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
        stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
      }
      String slotName = "test_with_spilled_txn";
      // Keep enough rows to exceed the 512 KB reorder buffer memory limit.
      int numInserts = 5000;

      Connection conn =
          getConnectionBuilder().withTServer(0).replicationConnect();
      PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

      createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
      try (Statement stmt = connection.createStatement()) {
        stmt.execute("BEGIN");
        for (int i = 0; i < numInserts / 2; i++) {
          stmt.execute(String.format(
              "INSERT INTO t1 VALUES(%s, '%s', true)", i, String.format("text_%d", i)));
        }
        stmt.execute("UPDATE t1 SET b = 'UPDATED_text_1' WHERE a = 1");
        for (int i = numInserts / 2; i < numInserts; i++) {
          stmt.execute(String.format(
              "INSERT INTO t1 VALUES(%s, '%s', true)", i, String.format("text_%d", i)));
        }
        stmt.execute("UPDATE t1 SET c = false WHERE a = 2");
        stmt.execute("COMMIT");
      }

      PGReplicationStream stream = replConnection.replicationStream()
                                       .logical()
                                       .withSlotName(slotName)
                                       .withStartPosition(LogSequenceNumber.valueOf(0L))
                                       .withSlotOption("proto_version", 1)
                                       .withSlotOption("publication_names", "pub")
                                       .start();

      List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
      // 1 Relation, 1 begin, 5000 insert, 2 update, 1 commit.
      result.addAll(receiveMessage(stream, 5005));

      List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
        {
          // Note: 0x138D = 5005 in decimal which is the lsn of the commit record as expected.
          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/138D"), 2));
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c' /* replicaIdentity */,
              Arrays.asList(
                  PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                  PgOutputRelationMessageColumn.CreateForComparison("b", 25),
                  PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
        }
      };
      for (int i = 0; i < numInserts / 2; i++) {
        expectedResult.add(
            PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
                Arrays.asList(
                    new PgOutputMessageTupleColumnValue(String.format("%d", i)),
                    new PgOutputMessageTupleColumnValue(String.format("text_%d", i)),
                    new PgOutputMessageTupleColumnValue("t")))));
      }
      expectedResult.add(PgOutputUpdateMessage.CreateForComparison(
          null,
          new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("UPDATED_text_1"),
                  new PgOutputMessageTupleColumnToasted()))));
      for (int i = numInserts / 2; i < numInserts; i++) {
        expectedResult.add(
            PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
                Arrays.asList(
                    new PgOutputMessageTupleColumnValue(String.format("%d", i)),
                    new PgOutputMessageTupleColumnValue(String.format("text_%d", i)),
                    new PgOutputMessageTupleColumnValue("t")))));
      }
      expectedResult.add(PgOutputUpdateMessage.CreateForComparison(
          null,
          new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("2"),
                  new PgOutputMessageTupleColumnToasted(),
                  new PgOutputMessageTupleColumnValue("f")))));
      expectedResult.add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/138D"), LogSequenceNumber.valueOf("0/138E")));

      assertEquals(expectedResult, result);
      try (Statement stmt = connection.createStatement();
           ResultSet rs = stmt.executeQuery(
               "SELECT spill_count FROM pg_stat_replication_slots "
                   + "WHERE slot_name = '" + slotName + "'")) {
        assertTrue(rs.next());
        assertTrue("Expected the transaction to spill to disk", rs.getLong("spill_count") > 0);
      }
      stream.close();
    } finally {
      for (HostAndPort tServer : tServers) {
        setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb",
            defaultMemoryLimitKb);
      }
    }
  }

  @Test
  public void testReplicationSpillsBasedOnMemoryConsumption() throws Exception {
    final String defaultMemoryLimitKb = "4096";
    final String memoryLimitKb = "64";
    Set<HostAndPort> tServers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tServer : tServers) {
      setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb", memoryLimitKb);
    }

    try {
      try (Statement stmt = connection.createStatement()) {
        stmt.execute("CREATE TABLE memory_spill_test (id int primary key, value text)");
        stmt.execute("CREATE PUBLICATION memory_spill_pub FOR ALL TABLES");
      }

      String slotName = "test_memory_based_spill";
      Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
      PGReplicationConnection replConnection =
          conn.unwrap(PGConnection.class).getReplicationAPI();
      createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

      try (Statement stmt = connection.createStatement()) {
        // Three changes are well below the legacy 4096-record threshold, but their payloads
        // exceed the 64 KB memory limit.
        stmt.execute(
            "INSERT INTO memory_spill_test "
                + "SELECT i, repeat('x', 131072) FROM generate_series(1, 3) AS i");
      }

      PGReplicationStream stream = replConnection.replicationStream()
          .logical()
          .withSlotName(slotName)
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .withSlotOption("proto_version", 1)
          .withSlotOption("publication_names", "memory_spill_pub")
          .start();

      assertEquals(6, receiveMessage(stream, 6).size());
      stream.close();
      conn.close();

      try (Statement stmt = connection.createStatement();
           ResultSet result = stmt.executeQuery(
               "SELECT spill_count FROM pg_stat_replication_slots "
                   + "WHERE slot_name = 'test_memory_based_spill'")) {
        assertTrue(result.next());
        assertTrue(result.getLong("spill_count") > 0);
      }
    } finally {
      for (HostAndPort tServer : tServers) {
        setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb", defaultMemoryLimitKb);
      }
    }
  }

  private static long getSpillTxns(Connection conn, String slotName) throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT spill_txns FROM pg_stat_replication_slots "
                 + "WHERE slot_name = '" + slotName + "'")) {
      assertTrue(rs.next());
      return rs.getLong("spill_txns");
    }
  }

  private void testReplicationWithSpilledTransactionAndRestart(boolean differentNode)
      throws Exception {
    // Set the reorder buffer memory limit low enough that Txn2 spills.
    final String defaultMemoryLimitKb = "4096";
    final String memoryLimitKb = "512";
    Set<HostAndPort> tServers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tServer : tServers) {
      setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb", memoryLimitKb);
    }

    try {
      try (Statement stmt = connection.createStatement()) {
        stmt.execute("DROP TABLE IF EXISTS t1");
        stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");
        // The UPDATE below omits column c, which must survive the spill and the restore after
        // the restart.
        stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
        stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
      }
      String slotName = "test_with_spilled_txn_restart_different_node";
      // Keep enough rows to exceed the 512 KB reorder buffer memory limit.
      int numInserts = 5000;

      Connection conn =
          getConnectionBuilder().withTServer(0).replicationConnect();
      PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

      createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
      try (Statement stmt = connection.createStatement()) {
        stmt.execute("INSERT INTO t1 VALUES(999999, '999999', true)");

        stmt.execute("BEGIN");
        for (int i = 0; i < numInserts; i++) {
          stmt.execute(String.format(
              "INSERT INTO t1 VALUES(%s, '%s', true)", i, String.format("text_%d", i)));
        }
        stmt.execute("UPDATE t1 SET b = 'UPDATED_text_1' WHERE a = 1");
        stmt.execute("COMMIT");
      }

      PGReplicationStream stream = replConnection.replicationStream()
                                       .logical()
                                       .withSlotName(slotName)
                                       .withStartPosition(LogSequenceNumber.valueOf(0L))
                                       .withSlotOption("proto_version", 1)
                                       .withSlotOption("publication_names", "pub")
                                       .start();

      List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
      // Txn1: 1 RELATION, 1 BEGIN, 1 INSERT, 1 COMMIT
      result.addAll(receiveMessage(stream, 4));

      // Txn2 (partially): 1 BEGIN, 2800 INSERT
      receiveMessage(stream, 2801);

      // Txn2's commit has been decoded, so it has already spilled. Replication slot stats are
      // local to each node; the first session ran on tserver 0, as does `connection`.
      assertEquals(1, getSpillTxns(connection, slotName));

      // Ack Txn1.
      // Note that getLastReceiveLSN() will return the LSN of the last record we read using
      // receiveMessage above which will be 2806.
      stream.setFlushedLSN(stream.getLastReceiveLSN());
      stream.forceUpdateStatus();
      waitForRestartLSN(connection, slotName, 4L);
      stream.close();
      conn.close();

      int secondSessionTServer = differentNode ? 1 : 0;
      conn = getConnectionBuilder().withTServer(secondSessionTServer).replicationConnect();
      replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

      stream = replConnection.replicationStream()
                   .logical()
                   .withSlotName(slotName)
                   // Streaming should begin after Txn1.
                   .withStartPosition(LogSequenceNumber.valueOf(0L))
                   .withSlotOption("proto_version", 1)
                   .withSlotOption("publication_names", "pub")
                   .start();

      // Txn2: 1 BEGIN, 1 RELATION, 5000 INSERT, 1 UPDATE, 1 COMMIT
      // The whole txn2 will be streamed again since we never received it fully.
      result.addAll(receiveMessage(stream, 5004));

      // Txn2 spills again in the second session. On the same node the stats entry of the first
      // session is reused, so the counts accumulate; a different node starts from zero.
      try (Connection secondSessionConn =
               getConnectionBuilder().withTServer(secondSessionTServer).connect()) {
        assertEquals(differentNode ? 1 : 2, getSpillTxns(secondSessionConn, slotName));
      }

      List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
        {
          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c' /* replicaIdentity */,
              Arrays.asList(
                  PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                  PgOutputRelationMessageColumn.CreateForComparison("b", 25),
                  PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
          add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("999999"),
                  new PgOutputMessageTupleColumnValue("999999"),
                  new PgOutputMessageTupleColumnValue("t")))));
          add(PgOutputCommitMessage.CreateForComparison(
              LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

          add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/138F"), 3));
          // Relation message gets sent again due to the restart.
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c' /* replicaIdentity */,
              Arrays.asList(
                  PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                  PgOutputRelationMessageColumn.CreateForComparison("b", 25),
                  PgOutputRelationMessageColumn.CreateForComparison("c", 16))));
        }
      };
      for (int i = 0; i < numInserts; i++) {
        expectedResult.add(
            PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
                Arrays.asList(
                    new PgOutputMessageTupleColumnValue(String.format("%d", i)),
                    new PgOutputMessageTupleColumnValue(String.format("text_%d", i)),
                    new PgOutputMessageTupleColumnValue("t")))));
      }
      expectedResult.add(PgOutputUpdateMessage.CreateForComparison(
          null,
          new PgOutputMessageTuple((short) 3,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("UPDATED_text_1"),
                  new PgOutputMessageTupleColumnToasted()))));
      expectedResult.add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/138F"), LogSequenceNumber.valueOf("0/1390")));

      assertEquals(expectedResult, result);
      stream.close();
      conn.close();
    } finally {
      for (HostAndPort tServer : tServers) {
        setServerFlag(tServer, "ysql_yb_reorderbuffer_max_memory_kb",
            defaultMemoryLimitKb);
      }
    }
  }

  @Test
  public void testReplicationWithSpilledTransactionAndRestartOnSameNode() throws Exception {
    testReplicationWithSpilledTransactionAndRestart(false /* differentNode */);
  }

  @Test
  public void testReplicationWithSpilledTransactionAndRestartOnDifferentNode() throws Exception {
    testReplicationWithSpilledTransactionAndRestart(true /* differentNode */);
  }

  // The aim is to assert that the replica identity which is sent in the RELATION message is the
  // value which existed at the time of stream creation. Future ALTER TABLE REPLICA IDENTITY
  // statement should have an impact.
  @Test
  public void testWithAlterReplicaIdentity() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b text)");

      // CHANGE is the default but we do it explicitly so that the tests do not need changing if we
      // change the default.
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
      stmt.execute("ALTER TABLE t2 REPLICA IDENTITY FULL");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "testWithAlterReplicaIdentity";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      // After the stream creation, we are changing the replica identity of each table.
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY NOTHING");
      stmt.execute("ALTER TABLE t2 REPLICA IDENTITY CHANGE");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 6));


    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/B" : "0/5"), txnDdl ? 4 : 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c' /* replicaIdentity */,
            Arrays.asList(
                PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'f' /* replicaIdentity */,
            Arrays.asList(
                PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/B" : "0/5"),
            LogSequenceNumber.valueOf(txnDdl ? "0/C" : "0/6")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testWithTestDecodingPlugin() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b text, c bool)");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text, c bool)");

      // CHANGE is the default but we do it explicitly so that the tests do not need changing if we
      // change the default.
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
      stmt.execute("ALTER TABLE t2 REPLICA IDENTITY FULL");
      stmt.execute("ALTER TABLE t3 REPLICA IDENTITY DEFAULT");
    }

    String slotName = "test_with_test_decoding";
    Connection conn =
        getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, "test_decoding");
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd', true)");
      stmt.execute("INSERT INTO t1 VALUES(2, 'defg', true)");
      stmt.execute("INSERT INTO t1 VALUES(3, 'hijk', false)");
      stmt.execute("UPDATE t1 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("UPDATE t1 SET b = NULL, c = false WHERE a = 2");
      stmt.execute("DELETE FROM t1 WHERE a = 2");

      stmt.execute("INSERT INTO t2 VALUES(1, 'abcd', true)");
      stmt.execute("UPDATE t2 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("DELETE FROM t2 WHERE a = 1");

      stmt.execute("INSERT INTO t3 VALUES(1, 'abcd', true)");
      stmt.execute("UPDATE t3 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("DELETE FROM t3 WHERE a = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", true)
                                     .start();

    List<String> result = new ArrayList<String>();
    result.addAll(receiveStringMessages(stream, 36));

    List<String> expectedResult = new ArrayList<String>() {
      {
        add("BEGIN 2");
        add("table public.t1: INSERT: a[integer]:1 b[text]:'abcd' c[boolean]:true");
        add("COMMIT 2");

        add("BEGIN 3");
        add("table public.t1: INSERT: a[integer]:2 b[text]:'defg' c[boolean]:true");
        add("COMMIT 3");

        add("BEGIN 4");
        add("table public.t1: INSERT: a[integer]:3 b[text]:'hijk' c[boolean]:false");
        add("COMMIT 4");

        add("BEGIN 5");
        add("table public.t1: UPDATE: a[integer]:1 b[text]:'updated_abcd'" +
                " c[boolean]:unchanged-toast-datum");
        add("COMMIT 5");

        add("BEGIN 6");
        add("table public.t1: UPDATE: a[integer]:2 b[text]:null " +
                "c[boolean]:false");
        add("COMMIT 6");

        add("BEGIN 7");
        add("table public.t1: DELETE: a[integer]:2");
        add("COMMIT 7");

        add("BEGIN 8");
        add("table public.t2: INSERT: a[integer]:1 b[text]:'abcd' c[boolean]:true");
        add("COMMIT 8");

        add("BEGIN 9");
        add("table public.t2: UPDATE: old-key: a[integer]:1 b[text]:'abcd' c[boolean]:true " +
                "new-tuple: a[integer]:1 b[text]:'updated_abcd' c[boolean]:true");
        add("COMMIT 9");

        add("BEGIN 10");
        add("table public.t2: DELETE: a[integer]:1 b[text]:'updated_abcd' c[boolean]:true");
        add("COMMIT 10");

        add("BEGIN 11");
        add("table public.t3: INSERT: a[integer]:1 b[text]:'abcd' c[boolean]:true");
        add("COMMIT 11");

        add("BEGIN 12");
        add("table public.t3: UPDATE: a[integer]:1 b[text]:'updated_abcd' " +
                "c[boolean]:true");
        add("COMMIT 12");

        add("BEGIN 13");
        add("table public.t3: DELETE: a[integer]:1");
        add("COMMIT 13");
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testStreamingWithSerializableDatabaseDefault() throws Exception {
    assertStreamingWithSerializableDefault("DATABASE " + DEFAULT_PG_DATABASE);
  }

  @Test
  public void testStreamingWithSerializableRoleDefault() throws Exception {
    assertStreamingWithSerializableDefault("ROLE " + TEST_PG_USER);
  }

  // The walsender reads at a passed read time, which a SERIALIZABLE transaction cannot use, so
  // streaming must work while the database or role defaults to SERIALIZABLE.
  private void assertStreamingWithSerializableDefault(String alterTarget) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("ALTER " + alterTarget + " SET default_transaction_isolation = 'serializable'");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "test_serializable_default", "test_decoding");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_serializable_default")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .start();
    assertEquals(
        Arrays.asList(
            "BEGIN",
            "table public.t1: INSERT: a[integer]:1 b[text]:'abcd'",
            "COMMIT"),
        receiveStringMessages(stream, 3));
    stream.close();

    // SQL on the same connection after streaming works and runs under SERIALIZABLE again.
    try (Statement stmt = conn.createStatement()) {
      assertOneRow(stmt, "SELECT * FROM t1", 1, "abcd");
      assertOneRow(stmt, "SHOW transaction_isolation", "serializable");

      // SHOW reads PG's setting, which streaming never changes. A read at yb_read_time checks the
      // isolation level pggate gets: pggate rejects it under SERIALIZABLE only.
      long readTime = getSingleRow(stmt,
          "SELECT ((EXTRACT (EPOCH FROM CURRENT_TIMESTAMP))*1000000)::bigint").getLong(0);
      stmt.execute("SET yb_read_time TO " + readTime);
      runInvalidQuery(stmt, "SELECT * FROM t1",
          "Transactions with serializable isolation can not be performed while yb_read_time "
              + "is set to nonzero");
    }
    conn.close();
  }

  // A client stops streaming while the walsender is still decoding a later transaction, then runs
  // SQL on the same connection.
  @Test
  public void testSqlAfterStoppingStreamMidTransaction() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "test_stop_mid_txn", "test_decoding");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (1, 'abcd')");
      // Large enough that the walsender is still decoding it when the client stops.
      stmt.execute("INSERT INTO t1 SELECT i, 'efgh' FROM generate_series(2, 10001) i");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_stop_mid_txn")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .start();
    assertEquals(
        Arrays.asList(
            "BEGIN",
            "table public.t1: INSERT: a[integer]:1 b[text]:'abcd'",
            "COMMIT"),
        receiveStringMessages(stream, 3));
    stream.close();

    try (Statement stmt = conn.createStatement()) {
      assertOneRow(stmt, "SELECT count(*) FROM t1", 10001L);
    }
    conn.close();
  }

  @Test
  public void testDynamicTableAdditionForTablesCreatedAfterStreamCreation() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String slotName = "test_dynamic_table_addition_slot_after_stream_creation";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t2 (a int primary key, b text)");
      stmt.execute("ALTER PUBLICATION pub ADD TABLE t2");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    Thread.sleep(kMultiplier * kPublicationRefreshIntervalSec * 2 * 1000);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t2 VALUES(3, 'ijkl')");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/8" : "0/4"), txnDdl ? 4 : 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("ijkl")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/8" : "0/4"),
            LogSequenceNumber.valueOf(txnDdl ? "0/9" : "0/5")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testDDLWithDynamicTableAddition() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String slotName = "test_ddl_with_dynamic_table_addition_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
    }

    Connection conn =
      getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO t2 VALUES(2, 'defg')");
      stmt.execute("COMMIT");

      stmt.execute("ALTER TABLE t1 DROP COLUMN b");

      stmt.execute("ALTER PUBLICATION pub ADD TABLE t2");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    Thread.sleep(kMultiplier * kPublicationRefreshIntervalSec * 2 * 1000);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(3)");
      stmt.execute("INSERT INTO t2 VALUES(4, 'qrst')");
      stmt.execute("COMMIT");

      stmt.execute("ALTER TABLE t2 ADD COLUMN c int");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(5)");
      stmt.execute("INSERT INTO t2 VALUES(6, 'uvwx', 10)");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 15));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/8"), txnDdl ? 5 : 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 1,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("3")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("4"),
            new PgOutputMessageTupleColumnValue("qrst")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/8"),
          LogSequenceNumber.valueOf(txnDdl ? "0/E" : "0/9")));


        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/15" : "0/C"), txnDdl ? 7 : 4));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 1,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("5")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25),
            PgOutputRelationMessageColumn.CreateForComparison("c", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("6"),
            new PgOutputMessageTupleColumnValue("uvwx"),
            new PgOutputMessageTupleColumnValue("10")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/15" : "0/C"),
          LogSequenceNumber.valueOf(txnDdl ? "0/16" : "0/D")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testDDLWithRestart() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String slotName = "test_ddl_with_restart_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
    }

    // To avoid publication refresh, set the flag to a very high value.
    Set<HostAndPort> tServers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tServer : tServers) {
      setServerFlag(tServer, "cdcsdk_publication_list_refresh_interval_secs", "10000");
      setServerFlag(tServer, "cdc_state_checkpoint_update_interval_ms", "0");
    }
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER TABLE t1 ADD COLUMN c int");

      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd', 10)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 1 BEGIN, 1 RELATION, 1 INSERT, 1 COMMIT
    result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/8" : "0/4"), txnDdl ? 3 : 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25),
                PgOutputRelationMessageColumn.CreateForComparison("c", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd"),
                new PgOutputMessageTupleColumnValue("10")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/8" : "0/4"),
            LogSequenceNumber.valueOf(txnDdl ? "0/9" : "0/5")));
      }
    };

    assertEquals(expectedResult, result);

    // Send feedback for txn1.
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, txnDdl ? 8L : 4L);
    // Before we restart, wait for the VWAL to make GetChanges call on each of the 3
    // tablets with the latest explicit checkpoint. Since, during these GetConsistentChanges calls,
    // response received will be empty, Walsender will sleep for 1s before sending the next call.
    // Therefore, on the safe side, we will wait for triple the time taken to make GetChanges on
    // all 3 tablets i.e. 3 * (3 * 1s (sleep by WS))
    Thread.sleep(kMultiplier * 3 * 3 * 1000);
    stream.close();
    conn.close();

     // Restart Walsender
    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
     stmt.execute("INSERT INTO t1 VALUES(2, 'xyz', 20)");
     stmt.execute("COMMIT");
    }

    stream = replConnection.replicationStream()
       .logical()
       .withSlotName(slotName)
       .withStartPosition(LogSequenceNumber.valueOf(txnDdl ? 9L : 5L))
       .withSlotOption("proto_version", 1)
       .withSlotOption("publication_names", "pub")
       .start();


    result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 4));

    expectedResult = new ArrayList<PgOutputMessage>() {
     {
       add(PgOutputBeginMessage.CreateForComparison(
           LogSequenceNumber.valueOf(txnDdl ? "0/B" : "0/7"), txnDdl ? 4 : 3));
       add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
           Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
               PgOutputRelationMessageColumn.CreateForComparison("b", 25),
               PgOutputRelationMessageColumn.CreateForComparison("c", 23))));
       add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
           Arrays.asList(
               new PgOutputMessageTupleColumnValue("2"),
               new PgOutputMessageTupleColumnValue("xyz"),
               new PgOutputMessageTupleColumnValue("20")))));
       add(PgOutputCommitMessage.CreateForComparison(
           LogSequenceNumber.valueOf(txnDdl ? "0/B" : "0/7"),
           LogSequenceNumber.valueOf(txnDdl ? "0/C" : "0/8")));
     }
   };
   assertEquals(expectedResult, result);
   stream.close();
  }

  @Test
  public void testWithWal2JsonPlugin() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text, c bool)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b text, c bool)");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text, c bool)");

      // CHANGE is the default but we do it explicitly so that the tests do not need changing if we
      // change the default.
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
      stmt.execute("ALTER TABLE t2 REPLICA IDENTITY FULL");
      stmt.execute("ALTER TABLE t3 REPLICA IDENTITY DEFAULT");
    }

    String slotName = "test_with_wal2json";
    Connection conn =
      getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, "wal2json");
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd', true)");
      stmt.execute("INSERT INTO t1 VALUES(2, 'defg', true)");
      stmt.execute("INSERT INTO t1 VALUES(3, 'hijk', false)");
      stmt.execute("UPDATE t1 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("UPDATE t1 SET b = NULL, c = false WHERE a = 2");
      stmt.execute("DELETE FROM t1 WHERE a = 2");

      stmt.execute("INSERT INTO t2 VALUES(1, 'abcd', true)");
      stmt.execute("UPDATE t2 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("DELETE FROM t2 WHERE a = 1");

      stmt.execute("INSERT INTO t3 VALUES(1, 'abcd', true)");
      stmt.execute("UPDATE t3 SET b = 'updated_abcd' WHERE a = 1");
      stmt.execute("DELETE FROM t3 WHERE a = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("include-xids", true)
      .start();

    List<String> result = new ArrayList<String>();
    result.addAll(receiveStringMessages(stream, 12));

    List<String> expectedResult = new ArrayList<String>() {
      {
        add(
          "{\"xid\":2,\"change\":[{\"kind\":\"insert\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[1,\"abcd\",true]}]}"
          );
        add(
          "{\"xid\":3,\"change\":[{\"kind\":\"insert\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[2,\"defg\",true]}]}"
        );
        add(
          "{\"xid\":4,\"change\":[{\"kind\":\"insert\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[3,\"hijk\",false]}]}"
        );
        add(
          "{\"xid\":5,\"change\":[{\"kind\":\"update\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"columnnames\":[\"a\",\"b\"],\"columntypes\":[\"integer\",\"text\"],"
          +"\"columnvalues\":[1,\"updated_abcd\"]}]}"
        );
        add(
          "{\"xid\":6,\"change\":[{\"kind\":\"update\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[2,null,false]}]}"
        );
        add(
          "{\"xid\":7,\"change\":[{\"kind\":\"delete\",\"schema\":\"public\",\"table\":\"t1\","
          +"\"oldkeys\":{\"keynames\":[\"a\"],\"keytypes\":[\"integer\"],\"keyvalues\":[2]}}]}"
        );
        add(
          "{\"xid\":8,\"change\":[{\"kind\":\"insert\",\"schema\":\"public\",\"table\":\"t2\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[1,\"abcd\",true]}]}"
        );
        add(
          "{\"xid\":9,\"change\":[{\"kind\":\"update\",\"schema\":\"public\",\"table\":\"t2\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[1,\"updated_abcd\",true],"
          +"\"oldkeys\":{\"keynames\":[\"a\",\"b\",\"c\"],"
          +"\"keytypes\":[\"integer\",\"text\",\"boolean\"],\"keyvalues\":[1,\"abcd\",true]}}]}"
        );
        add(
          "{\"xid\":10,\"change\":[{\"kind\":\"delete\","
          +"\"schema\":\"public\",\"table\":\"t2\","
          +"\"oldkeys\":{\"keynames\":[\"a\",\"b\",\"c\"],"
          +"\"keytypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"keyvalues\":[1,\"updated_abcd\",true]}}]}"
        );
        add(
          "{\"xid\":11,\"change\":[{\"kind\":\"insert\",\"schema\":\"public\",\"table\":\"t3\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[1,\"abcd\",true]}]}"
        );
        add(
          "{\"xid\":12,\"change\":[{\"kind\":\"update\",\"schema\":\"public\",\"table\":\"t3\","
          +"\"columnnames\":[\"a\",\"b\",\"c\"],\"columntypes\":[\"integer\",\"text\",\"boolean\"],"
          +"\"columnvalues\":[1,\"updated_abcd\",true],"
          +"\"oldkeys\":{\"keynames\":[\"a\"],\"keytypes\":[\"integer\"],\"keyvalues\":[1]}}]}"
        );
        add(
          "{\"xid\":13,\"change\":[{\"kind\":\"delete\",\"schema\":\"public\",\"table\":\"t3\","
          +"\"oldkeys\":{\"keynames\":[\"a\"],\"keytypes\":[\"integer\"],\"keyvalues\":[1]}}]}"
        );
      }
    };

    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testReplicaIdentityChangeShouldNotWorkWithPgoutput() throws Exception {
    String slotName = "test_replica_identity_change_with_pgoutput";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");

      // CHANGE is the default but we do it explicitly so that the tests do not need changing if we
      // change the default.
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    try {
      // This will fail since pgoutput does not support replica identity CHANGE.
      createSlot(replConnection, slotName, "pgoutput");
    } catch (PSQLException e) {
      assertTrue(e.getMessage().contains("Replica identity CHANGE is not supported for output"
        + " plugin pgoutput. Consider using output plugin yboutput instead."));
    }
  }

  @Test
  public void testDynamicTableWithReplicaIdentityChangeWithPgoutput() throws Exception {
    String slotName = "test_dynamic_table_replica_identity_change_with_pgoutput";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
      stmt.execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, "pgoutput");

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES(1, 'abcd')");
      // Dynamic tables are added to the CDC stream just after creation by a background task.
      // The replica identity stored for these tables is determined by the GFlag
      // ysql_yb_default_replica_identity whose default value is CHANGE.
      stmt.execute("CREATE TABLE t2 (a int primary key, b text)");
    }

    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES(3, 'mnop')");
      stmt.execute("INSERT INTO t2 VALUES(4, 'qrst')");
      stmt.execute("COMMIT");
    }

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    try {
      result.addAll(receiveMessage(stream, 12));
    } catch (PSQLException e) {
      assertTrue(e.getMessage().contains("replica identity CHANGE"));
      assertTrue(e.getMessage().contains("is not supported for output plugin pgoutput"));
    }
  }

  @Test
  public void testDefaultWalLevel() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      Row row = getSingleRow(stmt, "SHOW wal_level");
      assertEquals("logical", row.getString(0));
    }
  }

  @Test
  public void testWithAlterType() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b int)");
      stmt.execute("ALTER TABLE test ALTER COLUMN b TYPE text");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_with_alter_type";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abcd')");
      stmt.execute("INSERT INTO test VALUES(2, 'defg')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 5));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abcd")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("defg")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }
  @Test
  public void testWithDropAddPk() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b int)");
      stmt.execute("ALTER TABLE test DROP CONSTRAINT test_pkey");
      stmt.execute("ALTER TABLE test ADD CONSTRAINT test_b_pkey PRIMARY KEY (b)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_with_add_drop_pk";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 3)");
      stmt.execute("INSERT INTO test VALUES(1, 4)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 5));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("3")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("4")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testWithTruncate() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b int)");
      stmt.execute("INSERT INTO test VALUES(101, 103)");
      stmt.execute("INSERT INTO test VALUES(102, 104)");
      stmt.execute("TRUNCATE TABLE test");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_with_truncate";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 3)");
      stmt.execute("INSERT INTO test VALUES(2, 4)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 5));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("3")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("4")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  // Added with the fix for #24308.
  @Test
  public void testWithDropTable() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_1");
      stmt.execute("DROP TABLE IF EXISTS test_2");
      stmt.execute("CREATE TABLE test_1 (a int primary key, b int)");
      stmt.execute("CREATE TABLE test_2 (a int primary key, b int)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_1");
    }

    String slotName = "test_with_drop_table";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE test_2");
      stmt.execute("INSERT INTO test_1 VALUES(1, 1)");
    }

    // Sleep for some time so that master background thread removes dropped table from the
    // replica identity map.
    Thread.sleep(3000 * kMultiplier);
    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/6" : "0/4"), txnDdl ? 3 : 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/6" : "0/4"),
          LogSequenceNumber.valueOf(txnDdl ? "0/7" : "0/5")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testNullValueUpdates() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_1");
      stmt.execute("DROP TABLE IF EXISTS test_2");
      stmt.execute("CREATE TABLE test_1 (a INT PRIMARY KEY, b BIGINT, c text)");
      stmt.execute("CREATE TABLE test_2 (a INT PRIMARY KEY, b BIGINT, c text)");
      stmt.execute("ALTER TABLE test_1 REPLICA IDENTITY FULL");
      stmt.execute("ALTER TABLE test_2 REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName = "test_null_value_update";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_1 (a, c) VALUES (1, 'abc')");
      stmt.execute("INSERT INTO test_2 (a, c) VALUES (1, 'abc')");

      stmt.execute("UPDATE test_1 SET b = NULL WHERE a = 1");
      stmt.execute("UPDATE test_2 SET b = NULL WHERE a = 1");

      stmt.execute("DELETE FROM test_1 WHERE a = 1");
      stmt.execute("DELETE FROM test_2 WHERE a = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();

    result.addAll(receiveMessage(stream, 20));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_1", 'f',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 20),
            PgOutputRelationMessageColumn.CreateForComparison("c", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnNull(),
            new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_2", 'd',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 20),
            PgOutputRelationMessageColumn.CreateForComparison("c", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnNull(),
            new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
        add(PgOutputUpdateMessage.CreateForComparison(
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              // All columns for before image in FULL, same as in PG.
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnValue("abc"))),
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/D"), 5));
        add(PgOutputUpdateMessage.CreateForComparison(
          null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/D"), LogSequenceNumber.valueOf("0/E")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/10"), 6));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ false,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/10"), LogSequenceNumber.valueOf("0/11")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/13"), 7));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/13"), LogSequenceNumber.valueOf("0/14")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testYbGetCurrentHybridTimeLsn() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      ResultSet rs = stmt.executeQuery("SELECT yb_get_current_hybrid_time_lsn()");

      assertTrue(rs.next());
      assertEquals(1, rs.getMetaData().getColumnCount());
      assertEquals("int8", rs.getMetaData().getColumnTypeName(1));
    }
  }

  @Test
  public void testConsumptionOnSubsetOfTabletsFromMultipleSlots() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put(
            "allowed_preview_flags_csv", "ysql_yb_enable_consistent_replication_from_hash_range");
    tserverFlags.put("ysql_yb_enable_consistent_replication_from_hash_range", "true");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test");
      stmt.execute("CREATE TABLE test (a int primary key, b text) SPLIT INTO 2 tablets");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName1 = "test_slot_1";
    String slotName2 = "test_slot_2";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName1, YB_OUTPUT_PLUGIN_NAME);
    createSlot(replConnection, slotName2, YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test VALUES(1, 'abc')");
      stmt.execute("INSERT INTO test VALUES(2, 'def')");
      stmt.execute("INSERT INTO test VALUES(3, 'ghi')");
      stmt.execute("INSERT INTO test VALUES(4, 'jkl')");
      stmt.execute("INSERT INTO test VALUES(5, 'mno')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream1 = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName1)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        // test_slot_1 is expected to poll from tablet-1 whose start range is 0.
        .withSlotOption(HASH_RANGE_SLOT_OPTION, "0,32768")
        .start();

    // Transaction 1: 5 records (BEGIN, RELATION, INSERT (pk=1), INSERT(pk=5),
    // COMMIT)
    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream1, 5));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("5"),
                new PgOutputMessageTupleColumnValue("mno")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));
      }
    };
    assertEquals(expectedResult, result);

    // Close this stream and the connection.
    stream1.close();
    conn.close();

    Connection conn2 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection2 = conn2.unwrap(PGConnection.class).getReplicationAPI();

    PGReplicationStream stream2 = replConnection2.replicationStream()
        .logical()
        .withSlotName(slotName2)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        // test_slot_2 is expected to poll from tablet-2 whose start range is 32768.
        .withSlotOption(HASH_RANGE_SLOT_OPTION, "32768,65536")
        .start();

    // Transaction 1 - 6 records (BEGIN, RELATION, INSERT (pk=2), INSERT (pk=3),
    // INSERT (pk=4), COMMIT)
    result.clear();
    result.addAll(receiveMessage(stream2, 6));

    List<PgOutputMessage> expectedResult2 = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/6"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("def")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("ghi")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnValue("jkl")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/6"), LogSequenceNumber.valueOf("0/7")));
      }
    };
    assertEquals(expectedResult2, result);

    stream2.close();
  }

  @Test
  public void testOutOfBoundHashRangeWithSlot() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put(
            "allowed_preview_flags_csv", "ysql_yb_enable_consistent_replication_from_hash_range");
    tserverFlags.put("ysql_yb_enable_consistent_replication_from_hash_range", "true");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    String slotName = "test_slot_1";
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    String expectedErrorMessage = "hash_range out of bound";
    boolean exceptionThrown = false;
    try {
      replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .withSlotOption(HASH_RANGE_SLOT_OPTION, "32768,100000")
        .start();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  @Test
  public void testNonNumericHashRangeWithSlot() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put(
            "allowed_preview_flags_csv", "ysql_yb_enable_consistent_replication_from_hash_range");
    tserverFlags.put("ysql_yb_enable_consistent_replication_from_hash_range", "true");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    String slotName = "test_slot_1";
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    String expectedErrorMessage = "invalid value for hash_range";
    boolean exceptionThrown = false;
    try {
      replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .withSlotOption(HASH_RANGE_SLOT_OPTION, "123abc,456def")
        .start();
    } catch (PSQLException e) {
      exceptionThrown = true;
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }

    assertTrue("Expected an exception but wasn't thrown", exceptionThrown);
  }

  @Test
  public void testActivePidNull() throws Exception {
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    try (Statement statement = conn.createStatement()) {
      statement.execute(
            "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'test_decoding')"
      );
    }
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery("SELECT active_pid FROM pg_replication_slots");
      assertTrue(res.next());
      Integer activePid = res.getObject("active_pid", Integer.class);
      assertNull(activePid);
      res.close();
    }
    conn.close();
  }

  @Test
  public void testActivePidAndWalStatusPopulationOnStreamRestart() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("ysql_cdc_active_replication_slot_window_ms", "60000");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_1");
      stmt.execute("DROP TABLE IF EXISTS test_2");
      stmt.execute("CREATE TABLE test_1 (a int primary key, b int)");
      stmt.execute("CREATE TABLE test_2 (a int primary key, b int)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_1");
    }

    String slotName = "test_logical_replication_slot";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
      conn.unwrap(PGConnection.class).getReplicationAPI();
    replConnection.createReplicationSlot()
          .logical()
          .withSlotName(slotName)
          .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
          .make();
    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    LogSequenceNumber lastLsn = stream.getLastReceiveLSN();

    // Queried this way because when this test is run with Conn Mgr enabled in Auth
    // Passthrough mode, the process of authentication opens up a replication
    // backend for internal use, causing an extra row in pg_stat_replication.
    // Querying with a JOIN this way preserves the intent of the test while
    // simplifying assertions/checks in the test.
    // TODO (vikram.damle) (#31418): Once repl slot registering is disabled for
    // control backends, assert that only 1 entry is present in pg_stat_replication.
    String statReplicationQuery;
    if(isTestRunningWithConnectionManager()) {
      statReplicationQuery = "SELECT sr.pid FROM pg_stat_replication sr " +
          "JOIN pg_replication_slots rs ON sr.pid = rs.active_pid WHERE rs.slot_name = '"
          + slotName + "'";
    } else {
      statReplicationQuery = "SELECT pid FROM pg_stat_replication";
    }

    try (Statement stmt = connection.createStatement()) {

      ResultSet res1 = stmt.executeQuery(statReplicationQuery);
      int activePid1 = -2;
      assertTrue(res1.next());
      activePid1 = res1.getInt("pid");

      ResultSet res2 = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      int activePid2 = -1;
      assertTrue(res2.next());
      activePid2 = res2.getInt("active_pid");
      assertTrue(res2.getBoolean("active"));

      res2.close();
      assertEquals(activePid1, activePid2);
    }
    stream.close();
    conn.close();

    //Restarting connection
    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery("SELECT rs.active_pid FROM pg_replication_slots rs " +
          "WHERE rs.slot_name = '" + slotName + "'");
      assertTrue(res.next());
      int activePid = res.getInt("active_pid");
      assertTrue(res.wasNull());
      LOG.info(String.format("active_pid is %d", activePid));
      res.close();
    }

    //Creating new stream with same slot
    replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(lastLsn)
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    try (Statement stmt1 = connection.createStatement()) {
      ResultSet res1 = stmt1.executeQuery(statReplicationQuery);
      int activePid1 = -2;
      if (res1.next()) {
          activePid1 = res1.getInt("pid");
      }
      ResultSet res2 = stmt1.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      int activePid2 = -1;
      assertTrue(res2.next());
      activePid2 = res2.getInt("active_pid");
      assertTrue(res2.getBoolean("active"));
      String status = res2.getString("wal_status");
      assertEquals("reserved", status);

      res2.close();
      assertEquals(activePid1, activePid2);
    }
    conn.close();
  }

  @Test
  public void testActivePidPopulationFromDifferentTServers() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("ysql_cdc_active_replication_slot_window_ms", "60000");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_1");
      stmt.execute("DROP TABLE IF EXISTS test_2");
      stmt.execute("CREATE TABLE test_1 (a int primary key, b int)");
      stmt.execute("CREATE TABLE test_2 (a int primary key, b int)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_1");
    }

    String slotName = "test_logical_replication_slot";
    Connection conn1 = getConnectionBuilder().withTServer(0).replicationConnect();
    Connection conn2 = getConnectionBuilder().withTServer(1).replicationConnect();
    Connection conn2_2 = getConnectionBuilder().withTServer(1).replicationConnect();
    Connection conn3 = getConnectionBuilder().withTServer(2).replicationConnect();
    //Creating slot on 1st TServer
    PGReplicationConnection replConnection1 =
      conn1.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection1, slotName, YB_OUTPUT_PLUGIN_NAME);
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);

    //Acquiring slot on 2nd TServer
    PGReplicationConnection replConnection2 =
      conn2.unwrap(PGConnection.class).getReplicationAPI();
    PGReplicationStream stream = replConnection2.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);

    int activePid1 = -1;
    int activePid2 = -2;
    int activePid3 = -3;
    int activePid4 = -4;
    try (Statement stmt = conn2_2.createStatement()) {
      // Refer to comments in `testActivePidAndWalStatusPopulationOnStreamRestart`
      // reg. why a JOIN is being used here.
      // TODO (vikram.damle) (#31418): Assert no extra rows in pg_stat_replication
      // once initWalSender() is skipped for repl control backends.
      String statReplicationQuery;
      if(isTestRunningWithConnectionManager()) {
        statReplicationQuery = "SELECT sr.pid FROM pg_stat_replication sr " +
            "JOIN pg_replication_slots rs ON sr.pid = rs.active_pid WHERE rs.slot_name = '"
            + slotName + "'";
      } else {
        statReplicationQuery = "SELECT pid FROM pg_stat_replication";
      }
      ResultSet res1 = stmt.executeQuery(statReplicationQuery);
      assertTrue(res1.next());
      activePid1 = res1.getInt("pid");

      ResultSet res2 = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      assertTrue(res2.next());
      activePid2 = res2.getInt("active_pid");
      assertTrue(res2.getBoolean("active"));

      res2.close();
      assertEquals(activePid1, activePid2);
    }

    try (Statement stmt = conn1.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      assertTrue(res.next());
      activePid3 = res.getInt("active_pid");

      assertEquals(activePid2, activePid3);
    }

    try (Statement stmt = conn3.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      assertTrue(res.next());
      activePid4 = res.getInt("active_pid");

      assertEquals(activePid2, activePid4);
    }
    conn1.close();
    conn2.close();
    conn2_2.close();
    conn3.close();
  }

  @Test
  public void testBackendXminAndStatePopulation() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_1");
      stmt.execute("DROP TABLE IF EXISTS test_2");
      stmt.execute("CREATE TABLE test_1 (a int primary key, b int)");
      stmt.execute("CREATE TABLE test_2 (a int primary key, b int)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_1");
    }

    String slotName = "test_logical_replication_slot";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
      conn.unwrap(PGConnection.class).getReplicationAPI();
    replConnection.createReplicationSlot()
          .logical()
          .withSlotName(slotName)
          .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
          .make();
    replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    try (Statement stmt = connection.createStatement()) {
      ResultSet res1 = stmt.executeQuery("SELECT * FROM pg_stat_replication");
      assertTrue(res1.next());

      String state = res1.getString("state");
      assertEquals("streaming", state);

      // TODO(#30340): Once we start populating backend_xmin correctly in this view,
      // we should assert that xmin1 comes out equal to xmin2.
      int xmin1 = res1.getInt("backend_xmin");
      assertEquals(xmin1, 0);

      ResultSet res2 = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      int xmin2 = -1;
      assertTrue(res2.next());
      xmin2 = res2.getInt("xmin");

      res2.close();
      assertNotEquals(xmin2, xmin1);
    }
    conn.close();
  }

  // yb-master does not store failover or two_phase, so requests to set them must fail instead of
  // reporting success, through both the walsender and the SQL function.
  @Test
  public void testFailoverAndAlterReplicationSlotNotSupported() throws Exception {
    try (Connection conn = getConnectionBuilder().replicationConnect();
         Statement stmt = conn.createStatement()) {
      runInvalidQuery(stmt,
          "CREATE_REPLICATION_SLOT test_slot_failover LOGICAL pgoutput "
              + "(FAILOVER true, SNAPSHOT 'nothing')",
          "failover is not supported");

      stmt.execute("CREATE_REPLICATION_SLOT test_slot LOGICAL pgoutput (SNAPSHOT 'nothing')");
      runInvalidQuery(stmt, "ALTER_REPLICATION_SLOT test_slot (FAILOVER true)",
          "ALTER_REPLICATION_SLOT is not supported");
      runInvalidQuery(stmt, "ALTER_REPLICATION_SLOT test_slot (TWO_PHASE true)",
          "ALTER_REPLICATION_SLOT is not supported");
    }

    try (Statement stmt = connection.createStatement()) {
      runInvalidQuery(stmt,
          "SELECT * FROM pg_create_logical_replication_slot("
              + "'test_slot_failover_fn', 'pgoutput', false, false, true /* failover */)",
          "failover is not supported");

      ResultSet rs = stmt.executeQuery(
          "SELECT slot_name, failover, two_phase FROM pg_replication_slots");
      assertTrue(rs.next());
      assertEquals("test_slot", rs.getString("slot_name"));
      assertFalse(rs.getBoolean("failover"));
      assertFalse(rs.getBoolean("two_phase"));
      assertFalse(rs.next());
    }
  }

  @Test
  public void testWalStatusLost() throws Exception {
    Map<String, String> tserverFlags = super.getTServerFlags();
    tserverFlags.put("cdc_intent_retention_ms", "1");
    // cdc_intent_retention_ms must be larger than these intervals.
    tserverFlags.put("update_min_cdc_indices_interval_secs", "0");
    tserverFlags.put("update_min_cdc_indices_master_interval_secs", "0");
    tserverFlags.put("cdcsdk_retention_barrier_no_revision_interval_secs", "0");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    String slotName = "test_logical_replication_slot";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
      conn.unwrap(PGConnection.class).getReplicationAPI();
    replConnection.createReplicationSlot()
          .logical()
          .withSlotName(slotName)
          .withOutputPlugin(YB_OUTPUT_PLUGIN_NAME)
          .make();
    replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    try (Statement stmt = connection.createStatement()) {
      ResultSet res1 = stmt.executeQuery(String.format("SELECT * FROM pg_replication_slots"));
      assertTrue(res1.next());
      String status = res1.getString("wal_status");
      assertEquals("lost", status);
    }
    conn.close();
  }

  @Test
  public void testPgStatReplicationSlots() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE xyz (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }
    String slotName = "test_logical_replication_slot";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    Connection conn1 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();
    try (Statement stmt = conn1.createStatement()) {
      stmt.execute("INSERT INTO xyz (id) SELECT generate_series(1,40000)");
    }
    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 40002));
    try (Statement stmt = conn1.createStatement()) {
      ResultSet r1 = stmt.executeQuery(String.format("SELECT * FROM pg_stat_replication_slots"));
      assertTrue(r1.next());
      long spill_txns = r1.getLong("spill_txns");
      long spill_count = r1.getLong("spill_count");
      long spill_bytes = r1.getLong("spill_bytes");
      long total_txns = r1.getLong("total_txns");
      long total_bytes = r1.getLong("total_bytes");

      assertEquals(1, spill_txns);
      assertEquals(3, spill_count); // ceil(spill_bytes / (ysql_yb_reorderbuffer_max_memory_kb KB))
      assertEquals(8480000, spill_bytes); // 212*40000
      assertEquals(1, total_txns);
      assertEquals(8480000, total_bytes);

      stmt.execute("INSERT INTO xyz values (40001)");
      Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
      result.addAll(receiveMessage(stream, 3));
      r1 = stmt.executeQuery(String.format("SELECT * FROM pg_stat_replication_slots"));
      assertTrue(r1.next());
      spill_txns = r1.getLong("spill_txns");
      spill_count = r1.getLong("spill_count");
      spill_bytes = r1.getLong("spill_bytes");
      total_txns = r1.getLong("total_txns");
      total_bytes = r1.getLong("total_bytes");
      assertEquals(1, spill_txns);
      assertEquals(3, spill_count);
      assertEquals(8480000, spill_bytes);
      assertEquals(2, total_txns);
      assertEquals(8480212, total_bytes); // 212*40000 + 212

      // Reset the stat values
      stmt.executeQuery(String.format("SELECT pg_stat_reset_replication_slot(NULL)"));
      Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);

      ResultSet r2 = stmt.executeQuery(String.format("SELECT * FROM pg_stat_replication_slots"));
      assertTrue(r2.next());
      spill_txns = r2.getLong("spill_txns");
      spill_count = r2.getLong("spill_count");
      spill_bytes = r2.getLong("spill_bytes");
      total_txns = r2.getLong("total_txns");
      total_bytes = r2.getLong("total_bytes");
      assertEquals(0, spill_txns);
      assertEquals(0, spill_count);
      assertEquals(0, spill_bytes);
      assertEquals(0, total_txns);
      assertEquals(0, total_bytes);
    }
    stream.close();
    conn1.close();
    conn.close();
  }

  @Test
  public void testPgStatReplicationSlotsWithMultipleSlots() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE xyz (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    String slotName1 = "test_logical_replication_slot_1";
    String slotName2 = "test_logical_replication_slot_2";
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    Connection conn1 = getConnectionBuilder().withTServer(0).replicationConnect();
    Connection conn2 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection1 = conn1.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection1, slotName1, YB_OUTPUT_PLUGIN_NAME);

    List<PGReplicationStream> streams = new ArrayList<>();
    streams.add(replConnection1.replicationStream()
        .logical()
        .withSlotName(slotName1)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start());
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("INSERT INTO xyz (id) SELECT generate_series(1,40000)");
    }
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(streams.get(0), 40002));

    PGReplicationConnection replConnection2 = conn2.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection2, slotName2, YB_OUTPUT_PLUGIN_NAME);

    streams.add(replConnection2.replicationStream()
        .logical()
        .withSlotName(slotName2)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start());
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("INSERT INTO xyz (id) SELECT generate_series(40001,80000)");
    }
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);
    result.addAll(receiveMessage(streams.get(0), 40002));
    result.addAll(receiveMessage(streams.get(1), 40002));

    try (Statement stmt = conn.createStatement()) {
      ResultSet r1 = stmt.executeQuery(
        String.format("SELECT * FROM pg_stat_replication_slots WHERE slot_name='%s'", slotName1)
      );
      assertTrue(r1.next());
      long spill_txns = r1.getLong("spill_txns");
      long spill_count = r1.getLong("spill_count");
      long spill_bytes = r1.getLong("spill_bytes");
      long total_txns = r1.getLong("total_txns");
      long total_bytes = r1.getLong("total_bytes");

      assertEquals(2, spill_txns);
      assertEquals(6, spill_count);
      assertEquals(16960000, spill_bytes); // 2 * 212*40000
      assertEquals(2, total_txns);
      assertEquals(16960000, total_bytes);

      ResultSet r2 = stmt.executeQuery(
        String.format("SELECT * FROM pg_stat_replication_slots WHERE slot_name='%s'", slotName2)
      );
      assertTrue(r2.next());
      spill_txns = r2.getLong("spill_txns");
      spill_count = r2.getLong("spill_count");
      spill_bytes = r2.getLong("spill_bytes");
      total_txns = r2.getLong("total_txns");
      total_bytes = r2.getLong("total_bytes");

      assertEquals(1, spill_txns);
      assertEquals(3, spill_count);
      assertEquals(8480000, spill_bytes); // 212*40000
      assertEquals(1, total_txns);
      assertEquals(8480000, total_bytes);
    }
    for (PGReplicationStream stream : streams) {
      stream.close();
    }
    conn.close();
  }

  @Test
  public void testStartReplicationWhenLocalSlotArrayIsFull() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("max_replication_slots", "2");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection createConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        createConn.unwrap(PGConnection.class).getReplicationAPI();
    for (int i = 1; i <= 4; i++) {
      createSlot(replConnection, "slot_" + i, YB_OUTPUT_PLUGIN_NAME);
    }
    createConn.close();

    streamOnceOnTServer(0, "slot_1");
    streamOnceOnTServer(0, "slot_2");

    assertStartReplicationRefused(0, "slot_3");

    // Drop slot_1 via tserver 1. Only the dropping node releases its own entry, so tserver 0
    // keeps a stale entry for slot_1.
    try (Connection conn = getConnectionBuilder().withTServer(1).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_drop_replication_slot('slot_1')");
    }
    TestUtils.waitFor(() -> {
      try (Statement stmt = connection.createStatement()) {
        ResultSet rs = stmt.executeQuery(
            "SELECT count(*) FROM pg_replication_slots WHERE slot_name = 'slot_1'");
        return rs.next() && rs.getInt(1) == 0;
      }
    }, 10000);

    streamOnceOnTServer(0, "slot_3");

    assertStartReplicationRefused(0, "slot_4");

    streamOnceOnTServer(1, "slot_4");

    // An exclusive-lock drop takes no local entry, so it works through tserver 0 too.
    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET yb_enable_replication_slot_exclusive_lock = on");
      stmt.execute("SELECT pg_drop_replication_slot('slot_4')");
    }
  }

  @Test
  public void testConcurrentStartReplicationWhenLocalSlotArrayIsFull() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("max_replication_slots", "4");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection createConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        createConn.unwrap(PGConnection.class).getReplicationAPI();
    for (int i = 1; i <= 9; i++) {
      createSlot(replConnection, "slot_" + i, YB_OUTPUT_PLUGIN_NAME);
    }
    createConn.close();

    for (int i = 1; i <= 4; i++) {
      streamOnceOnTServer(0, "slot_" + i);
    }

    // Leaves stale entries on tserver 0.
    try (Connection conn = getConnectionBuilder().withTServer(1).connect();
         Statement stmt = conn.createStatement()) {
      for (int i = 1; i <= 4; i++) {
        stmt.execute("SELECT pg_drop_replication_slot('slot_" + i + "')");
      }
    }
    TestUtils.waitFor(() -> {
      try (Statement stmt = connection.createStatement()) {
        ResultSet rs = stmt.executeQuery("SELECT count(*) FROM pg_replication_slots"
            + " WHERE slot_name IN ('slot_1', 'slot_2', 'slot_3', 'slot_4')");
        return rs.next() && rs.getInt(1) == 0;
      }
    }, 10000);

    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = new ArrayList<>();
    for (int i = 5; i <= 8; i++) {
      Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
      String slotName = "slot_" + i;
      threads.add(new Thread(() -> {
        try (Connection c = conn) {
          openStream(c, slotName, "pub", 0).close();
        } catch (Exception e) {
          error.compareAndSet(null, e);
        }
      }));
    }
    threads.forEach(Thread::start);
    for (Thread t : threads) {
      t.join(60000);
      assertFalse(t.isAlive());
    }
    if (error.get() != null) {
      throw new AssertionError("Concurrent START_REPLICATION failed", error.get());
    }

    assertStartReplicationRefused(0, "slot_9");
  }

  @Test
  public void testMaxReplicationSlotsGucFollowsTServerFlag() throws Exception {
    Map<String, String> masterFlags = getMasterFlags();
    masterFlags.put("max_replication_slots", "11");
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("max_replication_slots", "11");
    // Overridden by the tserver flag.
    appendToYsqlPgConf(tserverFlags, "max_replication_slots=5");
    restartClusterWithFlags(masterFlags, tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      assertEquals("11", getSingleRow(stmt, "SHOW max_replication_slots").getString(0));
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection createConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        createConn.unwrap(PGConnection.class).getReplicationAPI();
    for (int i = 1; i <= 11; i++) {
      createSlot(replConnection, "slot_" + i, YB_OUTPUT_PLUGIN_NAME);
    }
    createConn.close();

    // More slots than the GUC default (10) fit in one node's array.
    for (int i = 1; i <= 11; i++) {
      streamOnceOnTServer(0, "slot_" + i);
    }
  }

  @Test
  public void testExclusiveDropReleasesLockOnError() throws Exception {
    try (Connection conn1 = getConnectionBuilder().withTServer(0).connect();
         Connection conn2 = getConnectionBuilder().withTServer(1).connect();
         Statement stmt1 = conn1.createStatement();
         Statement stmt2 = conn2.createStatement()) {
      stmt1.execute("SET yb_enable_replication_slot_exclusive_lock = on");
      stmt2.execute("SET yb_enable_replication_slot_exclusive_lock = on");

      // This drop fails after it takes the slot's lock. If the lock stayed held until conn1
      // closes, the drop on conn2 would fail to acquire it.
      runInvalidQuery(stmt1, "SELECT pg_drop_replication_slot('test_slot')", "does not exist");

      stmt2.execute("SELECT pg_create_logical_replication_slot('test_slot', 'pgoutput')");
      stmt2.execute("SELECT pg_drop_replication_slot('test_slot')");
    }
  }

  @Test
  public void testExclusiveAcquireReleasesLockOnError() throws Exception {
    try (Connection conn1 = getConnectionBuilder().withTServer(0).connect();
         Connection conn2 = getConnectionBuilder().withTServer(1).connect();
         Statement stmt1 = conn1.createStatement();
         Statement stmt2 = conn2.createStatement()) {
      stmt1.execute("SET yb_enable_replication_slot_exclusive_lock = on");
      stmt2.execute("SET yb_enable_replication_slot_exclusive_lock = on");

      // Acquire (the same code START_REPLICATION runs) fails after it takes the slot's lock.
      // If the lock stayed held until conn1 closes, the drop on conn2 would fail to acquire it.
      runInvalidQuery(stmt1, "SELECT pg_replication_slot_advance('test_slot', '0/1')",
          "does not exist");

      stmt2.execute("SELECT pg_create_logical_replication_slot('test_slot', 'pgoutput')");
      stmt2.execute("SELECT pg_drop_replication_slot('test_slot')");
    }
  }

  @Test
  public void testSqlAcquireWhenLocalSlotArrayIsFull() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("max_replication_slots", "1");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection createConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        createConn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "slot_1", YB_OUTPUT_PLUGIN_NAME);
    createSlot(replConnection, "slot_2", YB_OUTPUT_PLUGIN_NAME);
    createConn.close();

    streamOnceOnTServer(0, "slot_1");

    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      runInvalidQuery(stmt, "SELECT pg_replication_slot_advance('slot_2', '0/1')",
          "all replication slots are in use");
      // The error cleanup releases the acquired slot; the session must survive it.
      stmt.execute("SELECT 1");
    }
  }

  @Test
  public void testExclusiveDropFreesLocalEntry() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("max_replication_slots", "1");
    restartClusterWithFlags(Collections.emptyMap(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection createConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        createConn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "slot_1", YB_OUTPUT_PLUGIN_NAME);
    createSlot(replConnection, "slot_2", YB_OUTPUT_PLUGIN_NAME);

    streamOnceOnTServer(0, "slot_1");

    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET yb_enable_replication_slot_exclusive_lock = on");
      stmt.execute("SELECT pg_drop_replication_slot('slot_1')");
    }

    // slot_1 exists again, so only the drop can have freed its entry for slot_2.
    createSlot(replConnection, "slot_1", YB_OUTPUT_PLUGIN_NAME);
    createConn.close();

    streamOnceOnTServer(0, "slot_2");
  }

  private void streamOnceOnTServer(int tserver, String slotName) throws Exception {
    Connection conn = getConnectionBuilder().withTServer(tserver).replicationConnect();
    PGReplicationStream stream = openStream(conn, slotName, "pub", 0);
    stream.close();
    conn.close();
  }

  private void assertStartReplicationRefused(int tserver, String slotName) throws Exception {
    Connection conn = getConnectionBuilder().withTServer(tserver).replicationConnect();
    try {
      openStream(conn, slotName, "pub", 0);
      fail("START_REPLICATION should fail when the local slot array is full");
    } catch (PSQLException e) {
      assertTrue("Unexpected error: " + e.getMessage(),
          e.getMessage().contains("all replication slots are in use"));
    } finally {
      conn.close();
    }
  }

  @Test
  public void testPgVectorWithLogicalReplication() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    final String slotName = "test_pgvector_cdc_slot";

    try (Statement stmt = connection.createStatement()) {
      // Drop table if exists and create vector extension
      stmt.execute("DROP TABLE IF EXISTS test_table");
      stmt.execute("CREATE EXTENSION IF NOT EXISTS vector");
      stmt.execute("CREATE TABLE test_table (id int primary key, text_col text, " +
          "vector_col vector)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_table");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      // Single shard insert.
      stmt.execute("INSERT INTO test_table VALUES (1, 'abc', '[123,234,345,456,567,789]')");

      // Multi shard insert.
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO test_table VALUES (2, 'xyz', ('[123,456]'))");
      stmt.execute("INSERT INTO test_table VALUES (3, 'xyz', ('[123,456]'))");
      stmt.execute("INSERT INTO test_table VALUES (4, 'xyz', ('[123,456]'))");
      stmt.execute("INSERT INTO test_table VALUES (5, 'xyz', ('[123,456]'))");
      stmt.execute("COMMIT");

      // Update PK.
      stmt.execute("UPDATE test_table SET id = 0 WHERE id = 1");

      // Update vector column.
      stmt.execute("UPDATE test_table SET  vector_col = ('[123,456,789]') WHERE id = 2");

      // Update non vector column.
      stmt.execute("UPDATE test_table SET text_col = 'xyz' WHERE id = 2");

      // Multi shard update.
      stmt.execute("BEGIN");
      stmt.execute("UPDATE test_table SET text_col = 'mno' WHERE id > 3");
      stmt.execute("UPDATE test_table SET  vector_col = ('[0,0,0,0,0,0,0]') WHERE id < 3");
      stmt.execute("COMMIT");

      // DDL to drop column.
      stmt.execute("ALTER TABLE test_table DROP COLUMN text_col");

      // Single shard delete.
      stmt.execute("DELETE FROM test_table WHERE id = 5");

      // DDL to add column.
      stmt.execute("ALTER TABLE test_table ADD COLUMN int_col int");

      // Multi shard delete.
      stmt.execute("DELETE FROM test_table WHERE id < 3");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 35));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // Txn 1.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
            PgOutputRelationMessageColumn.CreateForComparison("text_col", 25),
            PgOutputRelationMessageColumn.CreateForComparison("vector_col", 8078))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("abc"),
            new PgOutputMessageTupleColumnValue("[123,234,345,456,567,789]")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        // Txn 2.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 3));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("2"),
            new PgOutputMessageTupleColumnValue("xyz"),
            new PgOutputMessageTupleColumnValue("[123,456]")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("3"),
            new PgOutputMessageTupleColumnValue("xyz"),
            new PgOutputMessageTupleColumnValue("[123,456]")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("4"),
            new PgOutputMessageTupleColumnValue("xyz"),
            new PgOutputMessageTupleColumnValue("[123,456]")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("5"),
            new PgOutputMessageTupleColumnValue("xyz"),
            new PgOutputMessageTupleColumnValue("[123,456]")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

        // Txn 3.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/E"), 4));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("0"),
            new PgOutputMessageTupleColumnValue("abc"),
            new PgOutputMessageTupleColumnValue("[123,234,345,456,567,789]")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/E"), LogSequenceNumber.valueOf("0/F")));

        // Txn 4.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/11"), 5));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnToasted(),
              new PgOutputMessageTupleColumnValue("[123,456,789]")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/11"), LogSequenceNumber.valueOf("0/12")));

        // Txn 5.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/14"), 6));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnValue("xyz"),
              new PgOutputMessageTupleColumnToasted()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/14"), LogSequenceNumber.valueOf("0/15")));

        // Txn 6.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/1A"), 7));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("4"),
              new PgOutputMessageTupleColumnValue("mno"),
              new PgOutputMessageTupleColumnToasted()))));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("5"),
              new PgOutputMessageTupleColumnValue("mno"),
              new PgOutputMessageTupleColumnToasted()))));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("0"),
              new PgOutputMessageTupleColumnToasted(),
              new PgOutputMessageTupleColumnValue("[0,0,0,0,0,0,0]")))));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnToasted(),
              new PgOutputMessageTupleColumnValue("[0,0,0,0,0,0,0]")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/1A"), LogSequenceNumber.valueOf("0/1B")));

        // Txn 7.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/20" : "0/1D"), txnDdl ? 9 : 8));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
            PgOutputRelationMessageColumn.CreateForComparison("vector_col", 8078))));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 2,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("5"),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/20" : "0/1D"),
          LogSequenceNumber.valueOf(txnDdl ? "0/21" : "0/1E")));

        // Txn 8.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/28" : "0/21"), txnDdl ? 11 : 9));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
            PgOutputRelationMessageColumn.CreateForComparison("vector_col", 8078),
            PgOutputRelationMessageColumn.CreateForComparison("int_col", 23))));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("0"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 3,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("2"),
              new PgOutputMessageTupleColumnNull(),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/28" : "0/21"),
          LogSequenceNumber.valueOf(txnDdl ? "0/29" : "0/22")));
      }
    };

    for (PgOutputMessage message : result) {
      assertTrue("Message not found in expected results: " + message,
                 expectedResult.contains(message));
    }

    stream.close();
    conn.close();
  }

  public String getVectorString(int n, int value) {
    StringBuilder vectorSb = new StringBuilder("[");
    for (int i = 0; i < n; i++) {
      if (i > 0) {
        vectorSb.append(",");
      }
      vectorSb.append("" + value);
    }
    vectorSb.append("]");
    return vectorSb.toString();
  }

  @Test
  public void testLargeVectorWithLogicalReplication() throws Exception {
    final String slotName = "test_large_vector_cdc_slot";
    String vector2048Ones = getVectorString(2048, 1);
    String vector2048Twos = getVectorString(2048, 2);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_table");
      stmt.execute("CREATE EXTENSION IF NOT EXISTS vector");
      stmt.execute("CREATE TABLE test_table (id int primary key, vector_col vector)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_table");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, '" + vector2048Ones + "')");
      stmt.execute("UPDATE test_table SET vector_col = '" + vector2048Twos + "' WHERE id = 1");
      stmt.execute("DELETE FROM test_table WHERE id = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 10));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // Txn 1 - Insert.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
            PgOutputRelationMessageColumn.CreateForComparison("vector_col", 8078))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue(vector2048Ones)))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        // Txn 2 - Update.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
        add(PgOutputUpdateMessage.CreateForComparison(null,
          new PgOutputMessageTuple((short) 2,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue(vector2048Twos)))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

        // Txn 3 - Delete.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 2,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));
      }
    };

    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testAddExtensionTypeColumnAfterSlotCreation() throws Exception {
    final String slotName = "test_add_extension_type_column_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION IF NOT EXISTS hstore");
      stmt.execute("CREATE TABLE test_table (id int PRIMARY KEY, note text)");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, "test_decoding");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, 'before the new column')");
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs hstore");
      stmt.execute("INSERT INTO test_table VALUES (2, 'with hstore', 'a=>1')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .withSlotOption("skip-empty-xacts", true)
                                     .start();

    List<String> result = receiveStringMessages(stream, 6);

    List<String> expectedResult = Arrays.asList(
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:1 note[text]:'before the new column'",
        "COMMIT",
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:2 note[text]:'with hstore' "
            + "hs[hstore]:'\"a\"=>\"1\"'",
        "COMMIT");
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  // #36725: the type did not exist when the slot was created, and the change before the DDLs uses
  // the old schema while sharing a GetConsistentChanges batch with the change after them. The
  // domain and array columns resolve to their base type when converting the values.
  @Test
  public void testCreateExtensionAndAddColumnsAfterSlotCreation() throws Exception {
    final String slotName = "test_create_extension_after_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP EXTENSION IF EXISTS hstore CASCADE");
      stmt.execute("CREATE TABLE test_table (id int PRIMARY KEY, note text, x int)");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, "test_decoding");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, 'before the DDLs', 10)");
      stmt.execute("CREATE EXTENSION hstore");
      stmt.execute("CREATE DOMAIN hstore_domain AS hstore");
      stmt.execute("ALTER TABLE test_table DROP COLUMN x");
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs hstore");
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs_array hstore[]");
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs_domain hstore_domain");
      stmt.execute("INSERT INTO test_table VALUES "
          + "(2, 'after the DDLs', 'a=>1', ARRAY['b=>2'::hstore], 'c=>3')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .withSlotOption("skip-empty-xacts", true)
                                     .start();

    List<String> result = receiveStringMessages(stream, 6);

    List<String> expectedResult = Arrays.asList(
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:1 note[text]:'before the DDLs' "
            + "x[integer]:10",
        "COMMIT",
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:2 note[text]:'after the DDLs' "
            + "hs[hstore]:'\"a\"=>\"1\"' hs_array[hstore[]]:'{\"\\\"b\\\"=>\\\"2\\\"\"}' "
            + "hs_domain[hstore_domain]:'\"c\"=>\"3\"'",
        "COMMIT");
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testUpdateAndDeleteExtensionTypeColumnAddedAfterSlotCreation() throws Exception {
    final String slotName = "test_update_delete_extension_type_column_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION IF NOT EXISTS hstore");
      stmt.execute("CREATE TABLE test_table (id int PRIMARY KEY, note text)");
      stmt.execute("ALTER TABLE test_table REPLICA IDENTITY FULL");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, "test_decoding");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs hstore");
      stmt.execute("INSERT INTO test_table VALUES (1, 'row', 'a=>1')");
      stmt.execute("UPDATE test_table SET hs = 'a=>2' WHERE id = 1");
      stmt.execute("DELETE FROM test_table WHERE id = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .withSlotOption("skip-empty-xacts", true)
                                     .start();

    List<String> result = receiveStringMessages(stream, 9);

    List<String> expectedResult = Arrays.asList(
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:1 note[text]:'row' hs[hstore]:'\"a\"=>\"1\"'",
        "COMMIT",
        "BEGIN",
        "table public.test_table: UPDATE: old-key: id[integer]:1 note[text]:'row' "
            + "hs[hstore]:'\"a\"=>\"1\"' new-tuple: id[integer]:1 note[text]:'row' "
            + "hs[hstore]:'\"a\"=>\"2\"'",
        "COMMIT",
        "BEGIN",
        "table public.test_table: DELETE: id[integer]:1 note[text]:'row' hs[hstore]:'\"a\"=>\"2\"'",
        "COMMIT");
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testAddExtensionTypeColumnAfterSlotCreationWithYbOutput() throws Exception {
    final String slotName = "test_add_extension_type_column_yboutput_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION IF NOT EXISTS hstore");
      stmt.execute("CREATE TABLE test_table (id int PRIMARY KEY, note text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, 'before the new column')");
      stmt.execute("ALTER TABLE test_table ADD COLUMN hs hstore");
      stmt.execute("INSERT INTO test_table VALUES (2, 'with hstore', 'a=>1')");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    // Read through the second transaction's COMMIT and keep the relations and inserts, so the
    // check does not depend on the LSNs or on the TYPE messages sent for hstore.
    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    int commits = 0;
    while (commits < 2) {
      PgOutputMessage message = receiveMessage(stream, 1).get(0);
      if (message instanceof PgOutputCommitMessage) {
        commits++;
      } else if (message instanceof PgOutputRelationMessage
                 || message instanceof PgOutputInsertMessage) {
        result.add(message);
      }
    }

    List<PgOutputMessage> expectedResult = Arrays.asList(
        PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
                PgOutputRelationMessageColumn.CreateForComparison("note", 25))),
        PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("before the new column")))),
        PgOutputRelationMessage.CreateForComparison("public", "test_table", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
                PgOutputRelationMessageColumn.CreateForComparison("note", 25),
                PgOutputRelationMessageColumn.CreateForComparison("hs"))),
        PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("with hstore"),
                new PgOutputMessageTupleColumnValue("\"a\"=>\"1\"")))));
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testPgoutputWithChangeReplicaIdentityNotInPublication() throws Exception {
    final String slotName = "test_pgoutput_and_change_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_table_1");
      stmt.execute("DROP TABLE IF EXISTS test_table_2");
      stmt.execute("CREATE TABLE test_table_1 (id int primary key, name text)");
      stmt.execute("CREATE TABLE test_table_2 (id int primary key, name text)");
      stmt.execute("ALTER TABLE test_table_1 REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_table_1");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, PG_OUTPUT_PLUGIN_NAME);

    // Sleep to ensure that pub refresh record is sent to the walsender before any DMLs.
    Thread.sleep(kPublicationRefreshIntervalSec * 2 * 1000);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table_1 VALUES (1, 'abc')");
      stmt.execute("UPDATE test_table_1 SET name = 'def' WHERE id = 1");
      stmt.execute("DELETE FROM test_table_1 WHERE id = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 10));
    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "test_table_1", 'd',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("id", 23),
            PgOutputRelationMessageColumn.CreateForComparison("name", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
        add(PgOutputUpdateMessage.CreateForComparison(
          // No before image in DEFAULT, so old tuple comes out as null.
          null,
          new PgOutputMessageTuple((short) 2,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnValue("def")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
        add(PgOutputDeleteMessage.CreateForComparison(/* hasKey */ true,
          new PgOutputMessageTuple((short) 2,
            Arrays.asList(
              new PgOutputMessageTupleColumnValue("1"),
              new PgOutputMessageTupleColumnNull()))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));
      }
    };
    assertEquals(expectedResult, result);

    // Close this stream and the connection.
    stream.close();
    conn.close();
  }

  @Test
  public void testRestartAfterDdl() throws Exception {
    Map<String, String> serverFlags = getTServerFlags();
    serverFlags.put("cdc_state_checkpoint_update_interval_ms", "0");
    restartClusterWithFlags(Collections.emptyMap(), serverFlags);

    final String slotName = "test_cdc_restart_after_ddl";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_table");
      stmt.execute("CREATE TABLE test_table (id SERIAL PRIMARY KEY, "
                    + "text_col TEXT DEFAULT 'default_val')");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE test_table");
    }

    // Create replication slot and initiate replication stream.
    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    // Insert a record and consume it.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table (text_col) VALUES ('first_record')");
    }

    // RELATION + BEGIN + INSERT + COMMIT.
    List<PgOutputMessage> firstInsertMessages = receiveMessage(stream, 4);
    assertEquals("Expected 4 messages for first insert", 4, firstInsertMessages.size());

    // Flush the LSN.
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();

    // Perform a DDL and insert a record with new schema.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER TABLE test_table ADD COLUMN new_col INT DEFAULT 42");
      stmt.execute("INSERT INTO test_table (text_col, new_col) VALUES ('second_record', 100)");
    }

    // Consume the records (RELATION + BEGIN + INSERT + COMMIT). These records are
    // not acknowledged yet so we should receive them again after restart.
    List<PgOutputMessage> ddlAndInsertMessages = receiveMessage(stream, 4);
    assertEquals(4, ddlAndInsertMessages.size());

    // Sleep to ensure that walsender calls GetConsistentChanges.
    Thread.sleep(kMultiplier * 5 * 1000);

    // Close the stream and connection and then restart.
    stream.close();
    conn.close();

    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();


    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table (text_col, new_col) VALUES ('third_record', 100)");
    }

    // Consume the records again (we should receive the DDL and second insert again).
    // i.e. RELATION + BEGIN + INSERT + COMMIT + BEGIN + INSERT + COMMIT.
    List<PgOutputMessage> restartMessages = receiveMessage(stream, 7);
    assertEquals(7, restartMessages.size());

    // Validate that we have received everything
    // Total expected messages: 4 (first relation + begin, insert1, commit)
    // + 4 (DDL + begin, insert2, commit) + 4 (DDL + begin, insert2, commit)
    // + 3 (begin, insert3, commit) = 15
    assertEquals(15,
        firstInsertMessages.size() + ddlAndInsertMessages.size() + restartMessages.size());

    stream.close();
    conn.close();
  }

  @Test
  public void testWal2jsonWithOriginId() throws Exception {
    final String slotName = "test_replication_with_origin_id";
    final String originId1 = "origin1";
    final String originId2 = "origin_2";

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS tbl1");
      stmt.execute("DROP TABLE IF EXISTS tbl2");
      stmt.execute("CREATE TABLE tbl1 (a INT PRIMARY KEY, b TEXT)");
      stmt.execute("CREATE TABLE tbl2 (a TEXT primary key) SPLIT INTO 2 TABLETS");
      stmt.execute("INSERT INTO tbl1 values (1,'a')");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");

      // Create 2 replication origins
      stmt.execute("SELECT pg_replication_origin_create('" + originId1 + "')");
      stmt.execute("SELECT pg_replication_origin_create('" + originId2 + "')");

      // Create replication slot
      createSlot(replConnection, slotName, WAL2JSON_PLUGIN_NAME);

      // Local insert
      stmt.execute("INSERT INTO tbl1 values (2,'b')");

      // Single tablet non distributed insert from origin 1
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("INSERT INTO tbl2 values ('row1')");

      // Batch update from origin 2
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId2 + "')");
      stmt.execute("BEGIN");
      stmt.execute("UPDATE tbl1 SET a = a + 10");
      stmt.execute("COMMIT");

      // Transactional DML from origin 1
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO tbl2 values ('row2')");
      stmt.execute("DELETE FROM tbl1 WHERE a = 12");
      stmt.execute("COMMIT");

      // Local delete
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("DELETE FROM tbl2 WHERE a = 'row2'");
    }

    // Consume the records
    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-origin", "1")
                                     .start();

    List<String> result = receiveStringMessages(stream, 5);
    assertEquals(5, result.size());
    JsonParser parser = new JsonParser();
    JsonObject jsonObject = parser.parse(result.get(0)).getAsJsonObject();
    // Change 1: Local insert
    LOG.info("JsonObjects: {}", jsonObject);
    validateChange(jsonObject, 0, 1);
    JsonArray changes = jsonObject.getAsJsonArray("change");
    JsonObject changeObject = changes.get(0).getAsJsonObject();
    assertEquals(changeObject.get("kind").getAsString(), "insert");
    assertEquals(changeObject.get("schema").getAsString(), "public");
    assertEquals(changeObject.get("table").getAsString(), "tbl1");
    JsonArray columnvalues = changeObject.getAsJsonArray("columnvalues");
    assertEquals(columnvalues.size(), 2);
    assertEquals(columnvalues.get(0).getAsInt(), 2);
    assertEquals(columnvalues.get(1).getAsString(), "b");

    // Change 2: Single tablet non distributed insert from origin 1
    jsonObject = parser.parse(result.get(1)).getAsJsonObject();
    validateChange(jsonObject, 1, 1);

    // Change 3: Batch update from origin 2
    jsonObject = parser.parse(result.get(2)).getAsJsonObject();
    validateChange(jsonObject, 2, 4);

    // Change 4: Transactional DML from origin 1
    jsonObject = parser.parse(result.get(3)).getAsJsonObject();
    validateChange(jsonObject, 1, 2);

    // Change 5: Local delete
    jsonObject = parser.parse(result.get(4)).getAsJsonObject();
    validateChange(jsonObject, 0, 1);

    stream.close();
    conn.close();
  }

  @Test
  public void testPgoutputWithOriginId() throws Exception {
    final String slotName = "test_replication_with_origin_id";
    final String originId1 = "origin1";
    final String originId2 = "origin_2";

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS tbl1");
      stmt.execute("DROP TABLE IF EXISTS tbl2");
      stmt.execute("CREATE TABLE tbl1 (a INT PRIMARY KEY, b TEXT)");
      stmt.execute("ALTER TABLE tbl1 REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE TABLE tbl2 (a TEXT primary key) SPLIT INTO 2 TABLETS");
      stmt.execute("ALTER TABLE tbl2 REPLICA IDENTITY DEFAULT");
      stmt.execute("INSERT INTO tbl1 values (1,'a')");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");

      // Create 2 replication origins
      stmt.execute("SELECT pg_replication_origin_create('" + originId1 + "')");
      stmt.execute("SELECT pg_replication_origin_create('" + originId2 + "')");

      // Create replication slot
      createSlot(replConnection, slotName, PG_OUTPUT_PLUGIN_NAME);

      // Local insert
      stmt.execute("INSERT INTO tbl1 values (2,'b')");

      // Single tablet non distributed insert from origin 1
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("INSERT INTO tbl2 values ('row1')");

      // Batch update from origin 2
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId2 + "')");
      stmt.execute("BEGIN");
      stmt.execute("UPDATE tbl1 SET b = 'c' WHERE a = 1");
      stmt.execute("UPDATE tbl1 SET b = 'd' WHERE a = 2");
      stmt.execute("COMMIT");

      // Transactional DML from origin 1
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO tbl2 values ('row2')");
      stmt.execute("DELETE FROM tbl1 WHERE a = 2");
      stmt.execute("COMMIT");

      // Local delete
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("DELETE FROM tbl2 WHERE a = 'row2'");
    }

    // Consume the records
    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> expectedResult = CreateMessages(
        // Change 1: Local insert
        PgOutputBeginMessage.Create("0/4", 2),
        PgOutputRelationMessage.Create("public", "tbl1", 'd',
            PgOutputRelationMessageColumn.Create("a", 23),
            PgOutputRelationMessageColumn.Create("b", 25)),
        PgOutputInsertMessage.Create("2", "b"),
        PgOutputCommitMessage.Create("0/4", "0/5"),

        // Change 2: Single tablet non distributed insert from origin 1
        PgOutputBeginMessage.Create("0/7", 3),
        PgOutputOriginMessage.Create(originId1),
        PgOutputRelationMessage.Create(
            "public", "tbl2", 'd', PgOutputRelationMessageColumn.Create("a", 25)),
        PgOutputInsertMessage.Create("row1"),
        PgOutputCommitMessage.Create("0/7", "0/8"),

        // Change 3: Insert from origin 1
        PgOutputBeginMessage.Create("0/B", 4),
        PgOutputOriginMessage.Create(originId2),
        PgOutputUpdateMessage.Create(true, "1", "c"),
        PgOutputUpdateMessage.Create(true, "2", "d"),
        PgOutputCommitMessage.Create("0/B", "0/C"),

        // Change 4: Transactional DML from origin 1
        PgOutputBeginMessage.Create("0/F", 5),
        PgOutputOriginMessage.Create(originId1),
        PgOutputInsertMessage.Create("row2"),
        PgOutputDeleteMessage.Create(true, "2", null),
        PgOutputCommitMessage.Create("0/F", "0/10"),

        // // Change 5: Local delete
        PgOutputBeginMessage.Create("0/12", 6),
        PgOutputDeleteMessage.Create(true, "row2"),
        PgOutputCommitMessage.Create("0/12", "0/13")
      );

    List<PgOutputMessage> result = receiveMessage(stream, 22);
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testPgoutputWithSharedOriginId() throws Exception {
    final String slotName = "test_replication_with_shared_origin_id";
    final String originId1 = "shared_origin1";
    final String originId2 = "shared_origin2";

    Connection replConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        replConn.unwrap(PGConnection.class).getReplicationAPI();
    Connection conn2 = getConnectionBuilder().withTServer(1).connect();

    try (Statement stmt1 = connection.createStatement();
         Statement stmt2 = conn2.createStatement()) {
      stmt1.execute("DROP TABLE IF EXISTS shared_origin_tbl1");
      stmt1.execute("DROP TABLE IF EXISTS shared_origin_tbl2");
      stmt1.execute("CREATE TABLE shared_origin_tbl1 (a INT PRIMARY KEY, b TEXT)");
      stmt1.execute("ALTER TABLE shared_origin_tbl1 REPLICA IDENTITY DEFAULT");
      stmt1.execute("CREATE TABLE shared_origin_tbl2 (a INT PRIMARY KEY, b TEXT)");
      stmt1.execute("ALTER TABLE shared_origin_tbl2 REPLICA IDENTITY DEFAULT");
      stmt1.execute("CREATE PUBLICATION shared_origin_pub FOR ALL TABLES");

      stmt1.execute("SELECT pg_replication_origin_create('" + originId1 + "')");
      stmt1.execute("SELECT pg_replication_origin_create('" + originId2 + "')");
      stmt1.execute("CREATE ROLE shared_origin_non_su LOGIN PASSWORD 'pwd'");
      createSlot(replConnection, slotName, PG_OUTPUT_PLUGIN_NAME);

      try (Connection nonSuConn = getConnectionBuilder()
               .withUser("shared_origin_non_su").withPassword("pwd").connect();
           Statement nonSuStmt = nonSuConn.createStatement()) {
        runInvalidQuery(
            nonSuStmt,
            "SELECT yb_replication_origin_session_setup_shared('" + originId1 + "')",
            "permission denied for function yb_replication_origin_session_setup_shared");
        runInvalidQuery(
            nonSuStmt,
            "SELECT yb_replication_origin_session_reset_shared()",
            "permission denied for function yb_replication_origin_session_reset_shared");
      }

      stmt1.execute("SELECT yb_replication_origin_session_setup_shared('" + originId1 + "')");
      stmt2.execute("SELECT yb_replication_origin_session_setup_shared('" + originId2 + "')");

      runInvalidQuery(
          stmt1,
          "SELECT pg_replication_origin_session_setup('" + originId2 + "')",
          "replication origin session already setup");
      runInvalidQuery(
          stmt1,
          "SELECT yb_replication_origin_session_setup_shared('" + originId2 + "')",
          "replication origin session already setup");

      stmt1.execute("CREATE TEMP TABLE shared_origin_temp(i int)");
      stmt1.execute("INSERT INTO shared_origin_temp VALUES (1)");
      stmt1.execute("DROP TABLE shared_origin_temp");
      stmt1.execute("INSERT INTO shared_origin_tbl1 values (1, 'from_origin1')");
      stmt2.execute("INSERT INTO shared_origin_tbl2 values (2, 'from_origin2')");

      stmt1.execute("SELECT yb_replication_origin_session_reset_shared()");
      stmt2.execute("SELECT yb_replication_origin_session_reset_shared()");
      stmt1.execute("INSERT INTO shared_origin_tbl1 values (3, 'local_after_reset')");

      stmt1.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      runInvalidQuery(
          stmt1,
          "SELECT yb_replication_origin_session_setup_shared('" + originId2 + "')",
          "cannot use shared replication origin session while an exclusive one is active");
      runInvalidQuery(
          stmt1,
          "SELECT yb_replication_origin_session_reset_shared()",
          "cannot reset shared replication origin session while an exclusive one is active");
      stmt1.execute("SELECT pg_replication_origin_session_reset()");

    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "shared_origin_pub")
                                     .start();

    List<PgOutputMessage> result = receiveMessage(stream, 13);
    int originMessages = 0;
    int origin1Messages = 0;
    int origin2Messages = 0;
    for (PgOutputMessage message : result) {
      if (message.messageType() == PgOutputMessageType.ORIGIN) {
        originMessages++;
      }
      if (message.equals(PgOutputOriginMessage.Create(originId1))) {
        origin1Messages++;
      }
      if (message.equals(PgOutputOriginMessage.Create(originId2))) {
        origin2Messages++;
      }
    }
    assertEquals(2, originMessages);
    assertEquals(1, origin1Messages);
    assertEquals(1, origin2Messages);

    stream.close();
    conn2.close();
    replConn.close();
  }

  @Test
  public void testSharedOriginIdDisabled() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    appendToYsqlPgConf(tserverFlags, "yb_enable_replication_origin_shared=false");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SELECT pg_replication_origin_create('disabled_shared_origin')");
      runInvalidQuery(
          stmt,
          "SELECT yb_replication_origin_session_setup_shared('disabled_shared_origin')",
          "yb_replication_origin_session_setup_shared requires "
              + "yb_enable_replication_origin_shared to be enabled");
      runInvalidQuery(
          stmt,
          "SELECT yb_replication_origin_session_reset_shared()",
          "yb_replication_origin_session_reset_shared requires "
              + "yb_enable_replication_origin_shared to be enabled");
    }
  }

  @Test
  public void testYboutputWithOriginIdCreatedAfterSlot() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    final String slotName = "test_replication_with_origin_id_post_slot";
    final String originId1 = "origin1_post";
    final String originId2 = "origin2_post";

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS tbl1");
      stmt.execute("DROP TABLE IF EXISTS tbl2");
      stmt.execute("CREATE TABLE tbl1 (a INT PRIMARY KEY, b TEXT)");
      stmt.execute("ALTER TABLE tbl1 REPLICA IDENTITY CHANGE");
      stmt.execute("CREATE TABLE tbl2 (a TEXT primary key) SPLIT INTO 2 TABLETS");
      stmt.execute("ALTER TABLE tbl2 REPLICA IDENTITY CHANGE");
      stmt.execute("INSERT INTO tbl1 values (1,'a')");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");

      // Create only origin1 BEFORE the slot.
      stmt.execute("SELECT pg_replication_origin_create('" + originId1 + "')");

      // Create replication slot. origin2 does not exist yet.
      createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

      // Create origin2 AFTER the slot exists.
      stmt.execute("SELECT pg_replication_origin_create('" + originId2 + "')");

      stmt.execute("INSERT INTO tbl1 values (2,'b')");

      // Single tablet non distributed insert from origin 1
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("INSERT INTO tbl2 values ('row1')");

      // Batch update from origin 2.
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId2 + "')");
      stmt.execute("BEGIN");
      stmt.execute("UPDATE tbl1 SET b = 'c' WHERE a = 1");
      stmt.execute("UPDATE tbl1 SET b = 'd' WHERE a = 2");
      stmt.execute("COMMIT");

      // Transactional DML from origin 1
      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("SELECT pg_replication_origin_session_setup('" + originId1 + "')");
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO tbl2 values ('row2')");
      stmt.execute("DELETE FROM tbl1 WHERE a = 2");
      stmt.execute("COMMIT");

      stmt.execute("SELECT pg_replication_origin_session_reset()");
      stmt.execute("DELETE FROM tbl2 WHERE a = 'row2'");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> expectedResult = CreateMessages(
        // Change 1: Local insert
        PgOutputBeginMessage.Create(txnDdl ? "0/6" : "0/4", txnDdl ? 3 : 2),
        PgOutputRelationMessage.Create("public", "tbl1", 'c',
            PgOutputRelationMessageColumn.Create("a", 23),
            PgOutputRelationMessageColumn.Create("b", 25)),
        PgOutputInsertMessage.Create("2", "b"),
        PgOutputCommitMessage.Create(txnDdl ? "0/6" : "0/4", txnDdl ? "0/7" : "0/5"),

        // Change 2: Single tablet non distributed insert from origin 1 (pre-slot origin)
        PgOutputBeginMessage.Create(txnDdl ? "0/9" : "0/7", txnDdl ? 4 : 3),
        PgOutputOriginMessage.Create(originId1),
        PgOutputRelationMessage.Create(
            "public", "tbl2", 'c', PgOutputRelationMessageColumn.Create("a", 25)),
        PgOutputInsertMessage.Create("row1"),
        PgOutputCommitMessage.Create(txnDdl ? "0/9" : "0/7", txnDdl ? "0/A" : "0/8"),

        // Change 3: Batch update from origin 2.
        PgOutputBeginMessage.Create(txnDdl ? "0/D" : "0/B", txnDdl ? 5 : 4),
        PgOutputOriginMessage.Create(originId2),
        PgOutputUpdateMessage.Create(true, "1", "c"),
        PgOutputUpdateMessage.Create(true, "2", "d"),
        PgOutputCommitMessage.Create(txnDdl ? "0/D" : "0/B", txnDdl ? "0/E" : "0/C"),

        // Change 4: Transactional DML from origin 1
        PgOutputBeginMessage.Create(txnDdl ? "0/11" : "0/F", txnDdl ? 6 : 5),
        PgOutputOriginMessage.Create(originId1),
        PgOutputInsertMessage.Create("row2"),
        PgOutputDeleteMessage.Create(true, "2", null),
        PgOutputCommitMessage.Create(txnDdl ? "0/11" : "0/F", txnDdl ? "0/12" : "0/10"),

        // Change 5: Local delete
        PgOutputBeginMessage.Create(txnDdl ? "0/14" : "0/12", txnDdl ? 7 : 6),
        PgOutputDeleteMessage.Create(true, "row2"),
        PgOutputCommitMessage.Create(txnDdl ? "0/14" : "0/12", txnDdl ? "0/15" : "0/13")
      );

    long deadlineMs = System.currentTimeMillis() + 60_000;
    List<PgOutputMessage> result = new ArrayList<>();
    while (result.size() < 22 && System.currentTimeMillis() < deadlineMs) {
      ByteBuffer buf = stream.readPending();
      if (buf != null) {
        result.add(PgOutputMessageDecoder.DecodeBytes(buf));
      } else {
        Thread.sleep(50);
      }
    }
    LOG.info("Received {} messages (expected 22)", result.size());
    assertEquals(expectedResult, result);

    stream.close();
    conn.close();
  }

  @Test
  public void testWithTableRewrite() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        false /* usePubRefresh */, false /* streamTablesWithoutPrimaryKey */);

    String slotName = "test_with_table_rewrite_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");
      stmt.execute("DROP TABLE IF EXISTS t3");
      stmt.execute("DROP TABLE IF EXISTS t4");
      stmt.execute("DROP TABLE IF EXISTS t5");

      stmt.execute("CREATE TABLE t1 (a int primary key, b int)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b int)");
      stmt.execute("CREATE TABLE t3 (a int , b int, PRIMARY KEY(a, b))");
      stmt.execute("CREATE TABLE t4 (a int primary key, b int)");
      stmt.execute("CREATE TABLE t5 (a int primary key, b int)");

      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn =
      getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    // Write a row to each table.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (1, 1)");
      stmt.execute("INSERT INTO t2 VALUES (1, 1)");
      stmt.execute("INSERT INTO t3 VALUES (1, 1)");
      stmt.execute("INSERT INTO t4 VALUES (1, 1)");
      stmt.execute("INSERT INTO t5 VALUES (1, 1)");
      stmt.execute("COMMIT");
    }

    // Perform DDLs that will cause a table rewrite. The table rewrites on t1 and t2
    // will cause the existing rows to be re-written. As a result we will resend the
    // rows from previous txn again. This behaviour is different from that of
    // Postgres, where the rows present before the rewrite are not streamed again.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER TABLE t1 ALTER COLUMN b TYPE BIGINT");
      stmt.execute("ALTER TABLE t2 ADD COLUMN serial_num SERIAL");
      stmt.execute("ALTER TABLE t3 DROP COLUMN b");
      // TODO(#29674): This should result in streaming a TRUNCATE message, similar to
      // RELATION messages.
      stmt.execute("TRUNCATE TABLE t4");
      stmt.execute("DROP TABLE t5");
    }

    // Write another row to each table after table rewrite.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (2, 2)");
      stmt.execute("INSERT INTO t2 VALUES (2, 2)");
      // After dropping a primary key column, table t3 does not have any pk and is
      // hence disqualified for CDC streaming. As a result the below insert to t3 will
      // not be streamed.
      stmt.execute("INSERT INTO t3 VALUES (2)");
      stmt.execute("INSERT INTO t4 VALUES (1, 1)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
      .logical()
      .withSlotName(slotName)
      .withStartPosition(LogSequenceNumber.valueOf(0L))
      .withSlotOption("proto_version", 1)
      .withSlotOption("publication_names", "pub")
      .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 12 from first txn, 8 from DDLs, 5 from third txn. With transactional DDL, the DDL of a
    // rewrite is decoded after the rewritten row, so the third txn re-sends the RELATIONs of t1
    // and t2.
    result.addAll(receiveMessage(stream, txnDdl ? 27 : 25));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // First txn.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/8"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t4", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t5", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/8"), LogSequenceNumber.valueOf("0/9")));

        // DDL for t1 and the re-written row.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/20" : "0/B"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 20))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/20" : "0/B"),
          LogSequenceNumber.valueOf(txnDdl ? "0/21" : "0/C")));

        // DDL for t2 and the re-written row.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/3C" : "0/E"), 4));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
          Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 23),
            PgOutputRelationMessageColumn.CreateForComparison("serial_num", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/3C" : "0/E"),
          LogSequenceNumber.valueOf(txnDdl ? "0/3D" : "0/F")));

        // Remaining txn.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/51" : "0/13"), txnDdl ? 8 : 5));
        if (txnDdl) {
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 20))));
        }
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("2"),
            new PgOutputMessageTupleColumnValue("2")))));
        if (txnDdl) {
          add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
              PgOutputRelationMessageColumn.CreateForComparison("b", 23),
              PgOutputRelationMessageColumn.CreateForComparison("serial_num", 23))));
        }
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("2"),
            new PgOutputMessageTupleColumnValue("2"),
            new PgOutputMessageTupleColumnValue("101")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
          Arrays.asList(
            new PgOutputMessageTupleColumnValue("1"),
            new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf(txnDdl ? "0/51" : "0/13"),
          LogSequenceNumber.valueOf(txnDdl ? "0/52" : "0/14")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  // TODO(#31908): Re-enable the test once support for colocated rewrite + CDC is added.
  @Ignore
  @Test
  public void testWithTableRewriteOnColocatedTable() throws Exception {
    setFlagsForDynamicTablesTest(getTServerFlags(), getMasterFlags(),
        false /* usePubRefresh */, false /* streamTablesWithoutPrimaryKey */);

    String slotName = "test_with_table_rewrite_colocated_slot";

    try (Statement stmt = connection.createStatement()) {
      stmt.executeUpdate("DROP DATABASE IF EXISTS col_db");
      stmt.executeUpdate("CREATE DATABASE col_db WITH colocation = true");
    }

    Connection colConn = getConnectionBuilder().withDatabase("col_db").connect();
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b int) WITH (COLOCATED = true)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b int) WITH (COLOCATED = true)");
      stmt.execute(
          "CREATE TABLE t3 (a int , b int, PRIMARY KEY(a, b)) WITH (COLOCATED = true)");
      stmt.execute("CREATE TABLE t4 (a int primary key, b int) WITH (COLOCATED = true)");
      stmt.execute("CREATE TABLE t5 (a int primary key, b int) WITH (COLOCATED = true)");

      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection replConn = getConnectionBuilder()
        .withDatabase("col_db").withTServer(0)
        .replicationConnect();
    PGReplicationConnection replConnection =
        replConn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    // Write a row to each table.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (1, 1)");
      stmt.execute("INSERT INTO t2 VALUES (1, 1)");
      stmt.execute("INSERT INTO t3 VALUES (1, 1)");
      stmt.execute("INSERT INTO t4 VALUES (1, 1)");
      stmt.execute("INSERT INTO t5 VALUES (1, 1)");
      stmt.execute("COMMIT");
    }

    // Perform DDLs that will cause a table rewrite. When a colocated table is
    // rewritten, cdc service sends a DELETE record with no pk which is filtered out
    // by the VWAL.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("ALTER TABLE t1 ALTER COLUMN b TYPE BIGINT");
      stmt.execute("ALTER TABLE t2 ADD COLUMN serial_num SERIAL");
      stmt.execute("ALTER TABLE t3 DROP COLUMN b");
      // TODO(#29674): This should result in streaming a TRUNCATE message, similar to
      // RELATION messages.
      stmt.execute("TRUNCATE TABLE t4");
      stmt.execute("DROP TABLE t5");
    }

    // Write another row to each table after table rewrite.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (2, 2)");
      stmt.execute("INSERT INTO t2 VALUES (2, 2)");
      // After dropping a primary key column, table t3 does not have any pk and is
      // hence disqualified for CDC streaming. As a result the below insert to t3 will
      // not be streamed.
      stmt.execute("INSERT INTO t3 VALUES (2)");
      stmt.execute("INSERT INTO t4 VALUES (1, 1)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    result.addAll(receiveMessage(stream, 25));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // First txn.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/8"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t4", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t5", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/8"), LogSequenceNumber.valueOf("0/9")));

        // Relation message corresponding to DDL for t1, the re-written row (INSERT).
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/B"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 20))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/B"), LogSequenceNumber.valueOf("0/C")));

        // Relation message corresponding to DDL for t2 and the re-written row (INSERT).
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/E"), 4));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23),
                PgOutputRelationMessageColumn.CreateForComparison("serial_num", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/E"), LogSequenceNumber.valueOf("0/F")));

        // Second txn.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/15"), 6));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("2")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 3,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("101")))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/15"), LogSequenceNumber.valueOf("0/16")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
    colConn.close();
    replConn.close();
  }

  @Test
  public void testAddDropPrimaryKey() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    setFlagsForDynamicTablesTest(super.getTServerFlags(), super.getMasterFlags(),
        false /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);

    String slotName = "test_add_drop_primary_key_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t1");
      stmt.execute("DROP TABLE IF EXISTS t2");

      stmt.execute("CREATE TABLE t1 (a int, b int)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b int)");

      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    // Write a row to each table.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (1, 1)");
      stmt.execute("INSERT INTO t2 VALUES (1, 1)");
      stmt.execute("COMMIT");
    }

    // Adding and dropping primary key on t1 and t2 respectively that will cause a table rewrite.
    // The table rewrites on t1 and t2 will cause the existing rows to be re-written. As a result we
    // will resend the rows from previous txn again. This behaviour is different from that of
    // Postgres, where the rows present before the rewrite are not streamed again.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER TABLE t1 ADD PRIMARY KEY (a)");
      stmt.execute("ALTER TABLE t2 DROP CONSTRAINT t2_pkey");
    }

    // Write another row to each table after table rewrite.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (2, 2)");
      stmt.execute("INSERT INTO t2 VALUES (2, 2)");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName(slotName)
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 6 from first txn, 8 from DDLs, 4 from third txn. With transactional DDL, the DDL of a rewrite
    // is decoded after the rewritten row, so the third txn re-sends the RELATIONs of t1 and t2.
    result.addAll(receiveMessage(stream, txnDdl ? 20 : 18));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // First txn.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/5"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/5"), LogSequenceNumber.valueOf("0/6")));

        // Add primary key DDL for t1 and the re-written row.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1E" : "0/8"), 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1E" : "0/8"),
            LogSequenceNumber.valueOf(txnDdl ? "0/1F" : "0/9")));

        // Drop primary key DDL for t2 and the re-written row.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/35" : "0/B"), 4));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("1")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/35" : "0/B"),
            LogSequenceNumber.valueOf(txnDdl ? "0/36" : "0/C")));

        // Remaining txn.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/39" : "0/F"), 5));
        if (txnDdl) {
          add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
              Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                  PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        }
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("2")))));
        if (txnDdl) {
          add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
              Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                  PgOutputRelationMessageColumn.CreateForComparison("b", 23))));
        }
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("2")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/39" : "0/F"),
            LogSequenceNumber.valueOf(txnDdl ? "0/3A" : "0/10")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
  }

  @Test
  public void testCdcStreamOnYbSystemBlocked() throws Exception {
    // Currently yb_system is only created if ysql_yb_enable_listen_notify is enabled on master.
    Map<String, String> masterFlags = super.getMasterFlags();
    masterFlags.put("ysql_yb_enable_listen_notify", "true");
    restartClusterWithFlags(masterFlags, Collections.emptyMap());
    BasePgListenNotifyTest.waitForNotificationsTableReady(connection, getConnectionBuilder());

    try (Connection ybSystemConn = getConnectionBuilder().withDatabase("yb_system").connect();
         Statement stmt = ybSystemConn.createStatement()) {
      stmt.execute("CREATE TABLE test_cdc_table (id INT PRIMARY KEY, val TEXT)");
      stmt.execute("CREATE PUBLICATION test_pub FOR ALL TABLES");
      try {
        stmt.execute(
            "SELECT pg_create_logical_replication_slot('test_cdc_slot', 'pgoutput')");
        fail("Expected replication slot creation on yb_system to fail");
      } catch (PSQLException e) {
        assertTrue("Expected error about yb_system CDC streams not supported, got: "
            + e.getMessage(),
            e.getMessage().contains("CDC streams are not supported for yb_system database"));
      } finally {
        stmt.execute("DROP PUBLICATION test_pub");
        stmt.execute("DROP TABLE test_cdc_table");
      }
    }
  }

  @Test
  public void testReservedSlotNamePrefix() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE PUBLICATION test_pub FOR ALL TABLES");
      try {
        stmt.execute(
            "SELECT pg_create_logical_replication_slot('yb_notifications_test', 'pgoutput')");
        fail("Expected replication slot creation with reserved prefix to fail");
      } catch (PSQLException e) {
        assertTrue("Expected error about reserved slot name, got: " + e.getMessage(),
            e.getMessage().contains("is reserved"));
      } finally {
        stmt.execute("DROP PUBLICATION test_pub");
      }
    }
  }

  // TODO(#31908): Re-enable the test once support for colocated rewrite + CDC is added.
  @Ignore
  @Test
  public void testColocatedDropPkThenDropIndex() throws Exception {
    setFlagsForDynamicTablesTest(getTServerFlags(), getMasterFlags(),
        false /* usePubRefresh */, true /* streamTablesWithoutPrimaryKey */);

    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tServer, "cdc_max_stream_intent_records", "100");
    }

    String slotName = "test_drop_pk_then_idx";

    try (Statement stmt = connection.createStatement()) {
      stmt.executeUpdate("DROP DATABASE IF EXISTS col_db");
      stmt.executeUpdate("CREATE DATABASE col_db WITH colocation = true");
    }

    Connection colConn = getConnectionBuilder().withDatabase("col_db").connect();
    Connection replConn = getConnectionBuilder()
        .withDatabase("col_db").withTServer(0)
        .replicationConnect();

    try (Statement stmt = colConn.createStatement()) {
      stmt.execute(
          "CREATE TABLE t1 (a int primary key, b int, c int, d text)"
          + " WITH (colocation = true)");
      stmt.execute("CREATE INDEX t1_b_idx ON t1(b)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    PGReplicationConnection replApi =
        replConn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replApi, slotName, YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute(
          "INSERT INTO t1 SELECT i, i*10, i*100, 'text_' || i"
          + " FROM generate_series(1, 250) AS s(i)");
      stmt.execute("COMMIT");

      stmt.execute("BEGIN");
      stmt.execute(
          "INSERT INTO t1 SELECT i, i*10, i*100, 'text_' || i"
          + " FROM generate_series(251, 500) AS s(i)");
      stmt.execute("COMMIT");

      stmt.execute("ALTER TABLE t1 DROP CONSTRAINT t1_pkey");
      stmt.execute("DROP INDEX t1_b_idx");
    }

    PGReplicationStream stream = replApi.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    // Two insert txns + one from the ALTER TABLE rewrite's backfill.
    int expectedTransactions = 3;
    int beginCount = 0;
    int commitCount = 0;

    while (commitCount < expectedTransactions) {
      PgOutputMessage msg = receiveMessage(stream, 1).get(0);
      if (msg instanceof PgOutputBeginMessage) beginCount++;
      else if (msg instanceof PgOutputCommitMessage) commitCount++;
    }

    assertEquals(beginCount, commitCount);
    assertEquals(expectedTransactions, commitCount);

    stream.close();
    colConn.close();
    replConn.close();
  }

  @Test
  public void testRestartTimeMovementWithNoWorkload() throws Exception {
    String slotName = "test_restart_time_movement";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS test_table");
      stmt.execute("CREATE TABLE test_table (a int primary key, b text)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tServer, "cdcsdk_update_restart_time_interval_secs", "0");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO test_table VALUES (1, 'hello')");
    }

    // Ack the txn, so that nothing more is left to stream.
    receiveMessage(stream, 4);
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, 4L);

    long restartCommitHtBefore = getRestartCommitHt(connection, slotName);

    // Sleep with no workload. GetConsistentChanges should move the restart time forward.
    int sleepDurationSec = 10 * kMultiplier;
    Thread.sleep(sleepDurationSec * 1000);

    long restartCommitHtAfter = getRestartCommitHt(connection, slotName);
    assertTrue(restartCommitHtAfter > restartCommitHtBefore);
    LOG.info("Restart time before movement: {} after movement: {}",
        restartCommitHtBefore, restartCommitHtAfter);

    stream.close();
    conn.close();
  }

  private long getRestartCommitHt(Connection connection, String slotName) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format(
          "select yb_restart_commit_ht from pg_replication_slots where slot_name = '%s'",
          slotName));
      assertTrue(res.next());
      return res.getLong("yb_restart_commit_ht");
    }
  }

  @Test
  public void testExclusiveReplicationSlotAcquireAcrossTservers() throws Exception {
    restartClusterWithFlags(getMasterFlags(), getTServerFlagsWithExclusiveLock());

    String slotName = "excl_slot_test";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_excl");
      stmt.execute("CREATE TABLE t_excl(k int primary key, v text)");
      stmt.execute("INSERT INTO t_excl VALUES (1, 'a')");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");

    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    try {
      String expectedErrorMessage = "could not acquire replication slot";
      boolean exceptionThrown = false;
      Connection replConn2 = getConnectionBuilder().withTServer(2).replicationConnect();
      PGReplicationConnection replApi2 =
          replConn2.unwrap(PGConnection.class).getReplicationAPI();
      try {
        replApi2.replicationStream()
            .logical()
            .withSlotName(slotName)
            .withStartPosition(LogSequenceNumber.valueOf(0L))
            .start();
      } catch (PSQLException e) {
        exceptionThrown = true;
        if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
          LOG.info("Expected exception", e);
        } else {
          fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
              e.getMessage(), expectedErrorMessage));
        }
      }
      assertTrue("Expected slot acquire to fail for second consumer", exceptionThrown);
      replConn2.close();
    } finally {
      stream0.close();
      replConn0.close();
    }
  }

  @Test
  public void testSecondConsumerAcquiresSlotAfterHeartbeatLoss() throws Exception {
    Map<String, String> tserverFlags = getTServerFlagsWithExclusiveLock();
    tserverFlags.put("transaction_heartbeat_usec", Integer.toString(500000 * kMultiplier));
    tserverFlags.put("transaction_max_missed_heartbeat_periods", "2");
    tserverFlags.put("transaction_check_interval_usec", Integer.toString(200000 * kMultiplier));
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    String slotName = "heartbeat_loss_slot";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_heartbeat_loss");
      stmt.execute("CREATE TABLE t_heartbeat_loss(k int primary key, v text)");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replApi0, slotName, "test_decoding");

    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    PGReplicationStream stream1 = null;
    Connection replConn1 = null;
    try {
      // Heartbeats stop reaching the coordinator, so the transaction that holds the slot expires
      // and its lock goes away. Same outcome as a partition between them.
      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        assertTrue(miniCluster.getClient().setFlag(
            tServer, "transaction_disable_heartbeat_in_tests", "true", true));
      }

      final int maxAttempts = 30;
      final int sleepBetweenAttemptsMs = 2000 * kMultiplier;
      for (int attempt = 1; attempt <= maxAttempts; attempt++) {
        try {
          replConn1 = getConnectionBuilder().withTServer(1).replicationConnect();
          PGReplicationConnection replApi1 =
              replConn1.unwrap(PGConnection.class).getReplicationAPI();
          stream1 = replApi1.replicationStream()
              .logical()
              .withSlotName(slotName)
              .withStartPosition(LogSequenceNumber.valueOf(0L))
              .start();
          LOG.info("Second consumer acquired slot on attempt {}", attempt);
          break;
        } catch (PSQLException e) {
          if (replConn1 != null) {
            replConn1.close();
            replConn1 = null;
          }
          if (attempt == maxAttempts) {
            throw e;
          }
          LOG.info("Attempt {} failed, retrying in {}ms: {}", attempt, sleepBetweenAttemptsMs,
                   e.getMessage());
          Thread.sleep(sleepBetweenAttemptsMs);
        }
      }
      assertNotNull("Expected a second consumer to acquire the slot", stream1);

      PGReplicationStream closingStream = stream0;
      Connection closingConn = replConn0;
      stream0 = null;
      replConn0 = null;
      closingStream.close();
      closingConn.close();

      try (Connection conn = getConnectionBuilder().withTServer(0).connect();
           Statement stmt = conn.createStatement();
           ResultSet res = stmt.executeQuery("SELECT 1")) {
        assertTrue(res.next());
        assertEquals(1, res.getInt(1));
      }
    } finally {
      if (stream0 != null) {
        stream0.close();
      }
      if (replConn0 != null) {
        replConn0.close();
      }
      if (stream1 != null) {
        stream1.close();
      }
      if (replConn1 != null) {
        replConn1.close();
      }
    }
  }

  /**
   * Loses the session-level transaction that holds a walsender's slot lock, and checks that the
   * walsender stops and that another consumer can then stream the slot.
   *
   * @param heartbeatsRecover whether heartbeats resume, or keep failing as during a partition.
   */
  private void checkWalsenderStopsAfterSlotLockLost(String slotName, boolean heartbeatsRecover)
      throws Exception {
    Map<String, String> tserverFlags = getTServerFlagsWithExclusiveLock();
    // The transaction coordinator expires a transaction after 4 missed heartbeats (2s).
    tserverFlags.put("transaction_heartbeat_usec", Integer.toString(500000 * kMultiplier));
    tserverFlags.put("transaction_max_missed_heartbeat_periods", "4");
    tserverFlags.put("transaction_check_interval_usec", Integer.toString(200000 * kMultiplier));
    // Idle expiry of the walsender's PG session also stops it. Keep that out of the wait below.
    tserverFlags.put("pg_client_session_expiration_ms", "600000");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_lock_lost");
      stmt.execute("CREATE TABLE t_lock_lost(k int primary key, v text)");
    }

    try (Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect()) {
      PGReplicationConnection replApi0 =
          replConn0.unwrap(PGConnection.class).getReplicationAPI();
      createSlot(replApi0, slotName, "test_decoding");

      PGReplicationStream stream0 = replApi0.replicationStream()
          .logical()
          .withSlotName(slotName)
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .start();

      final String failHeartbeatsFlag = "TEST_simulate_failing_pg_session_txn_heartbeats";
      if (heartbeatsRecover) {
        // With this flag heartbeats are not sent but count as successful, so the tserver only
        // learns of the expiry from the first real heartbeat.
        setTServerFlag("transaction_disable_heartbeat_in_tests", "true");
        Thread.sleep(5000 * kMultiplier);
        setTServerFlag("transaction_disable_heartbeat_in_tests", "false");
      } else {
        setTServerFlag(failHeartbeatsFlag, "true");
      }

      TestUtils.waitFor(() -> {
        try {
          stream0.readPending();
          return false;
        } catch (PSQLException e) {
          LOG.info("First consumer's stream failed: {}", e.getMessage());
          return true;
        }
      }, 60000 * kMultiplier);

      if (!heartbeatsRecover) {
        setTServerFlag(failHeartbeatsFlag, "false");
      }
    }

    // The lock is free once the first walsender's session is cleaned up.
    TestUtils.waitFor(() -> {
      try (Connection replConn1 = getConnectionBuilder().withTServer(1).replicationConnect()) {
        replConn1.unwrap(PGConnection.class).getReplicationAPI()
            .replicationStream()
            .logical()
            .withSlotName(slotName)
            .withStartPosition(LogSequenceNumber.valueOf(0L))
            .start()
            .close();
        return true;
      } catch (PSQLException e) {
        LOG.info("Second consumer could not stream yet: {}", e.getMessage());
        return false;
      }
    }, 60000 * kMultiplier);
  }

  @Test
  public void testWalsenderStopsAfterSlotLockLost() throws Exception {
    checkWalsenderStopsAfterSlotLockLost("lock_lost_slot", true /* heartbeatsRecover */);
  }

  @Test
  public void testWalsenderStopsWhileSlotLockHeartbeatsFail() throws Exception {
    checkWalsenderStopsAfterSlotLockLost("heartbeats_fail_slot", false /* heartbeatsRecover */);
  }

  private void waitForAllTabletReplicasToBeVoters() throws Exception {
    YBClient client = miniCluster.getClient();
    Set<HostAndPort> masterAddresses = miniCluster.getMasters().keySet();
    TestUtils.waitFor(() -> {
      try {
        for (TableInfo table : client.getTablesList(null, false, null).getTableInfoList()) {
          for (LocatedTablet tablet :
               client.openTableByUUID(table.getId().toStringUtf8()).getTabletsLocations(10000)) {
            List<LocatedTablet.Replica> replicas = tablet.getReplicas();
            // The sys catalog and YCQL virtual tables are hosted by the masters.
            boolean onMasters = replicas.stream().anyMatch(r -> r.getRpcHost() != null
                && masterAddresses.contains(HostAndPort.fromParts(r.getRpcHost(), r.getRpcPort())));
            int expectedReplicas =
                onMasters ? miniCluster.getNumMasters() : miniCluster.getNumTServers();
            if (replicas.size() != expectedReplicas ||
                !replicas.stream().allMatch(r -> r.getMemberType().equals("VOTER"))) {
              LOG.info("{}.{} is not voter ready yet",
                  table.getNamespace().getName(), table.getName());
              return false;
            }
          }
        }
        return true;
      } catch (Exception e) {
        LOG.info("Tablets not ready yet: {}", e.getMessage());
        return false;
      }
    }, 120000 * kMultiplier);
  }

  private int waitForNewActivePid(String slotName, int previousPid) throws Exception {
    AtomicInteger activePid = new AtomicInteger();
    TestUtils.waitFor(() -> {
      try (Statement stmt = connection.createStatement()) {
        ResultSet res = stmt.executeQuery(String.format(
            "SELECT active_pid FROM pg_replication_slots WHERE slot_name = '%s'", slotName));
        if (!res.next()) {
          return false;
        }
        int pid = res.getInt("active_pid");
        activePid.set(pid);
        return !res.wasNull() && pid != previousPid;
      }
    }, 10000 * kMultiplier);
    return activePid.get();
  }

  @Test
  public void testActivePidKeptWhenPreviousConsumerSessionExpires() throws Exception {
    // Holds back the TServer's cleanup of an exited backend's session until the next consumer is
    // streaming.
    final int sessionCleanupDelayMs = 3000 * kMultiplier;
    Map<String, String> tserverFlags = getTServerFlagsWithExclusiveLock();
    tserverFlags.put("TEST_delay_before_complete_expired_pg_sessions_shutdown_ms",
        Integer.toString(sessionCleanupDelayMs));
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    String slotName = "active_pid_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id int PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection oldConsumer = getConnectionBuilder().withTServer(0).replicationConnect();
    createSlot(oldConsumer.unwrap(PGConnection.class).getReplicationAPI(), slotName,
        YB_OUTPUT_PLUGIN_NAME);
    openStream(oldConsumer, slotName, "pub", 0);
    int oldPid = waitForNewActivePid(slotName, 0);

    // The consumer drops its connection mid-stream, as a crashed client would.
    oldConsumer.close();
    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      TestUtils.waitFor(() -> {
        ResultSet res = stmt.executeQuery(
            "SELECT count(*) FROM pg_stat_activity WHERE pid = " + oldPid);
        return res.next() && res.getInt(1) == 0;
      }, 10000 * kMultiplier);
    }

    Connection newConsumer = getConnectionBuilder().withTServer(0).replicationConnect();
    openStream(newConsumer, slotName, "pub", 0);
    int newPid = waitForNewActivePid(slotName, oldPid);

    // Outlive the cleanup of the old consumer's session.
    Thread.sleep(2 * sessionCleanupDelayMs);
    try (Statement stmt = connection.createStatement()) {
      ResultSet res = stmt.executeQuery(String.format(
          "SELECT active_pid FROM pg_replication_slots WHERE slot_name = '%s'", slotName));
      assertTrue(res.next());
      assertEquals(Integer.valueOf(newPid), res.getObject("active_pid", Integer.class));
    }
    newConsumer.close();
  }

  @Test
  public void testSlotLockReleasedOnTserverCrash() throws Exception {
    restartClusterWithFlags(getMasterFlags(), getTServerFlagsWithExclusiveLock());

    String slotName = "crash_tserver_slot";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_crash");
      stmt.execute("CREATE TABLE t_crash(k int primary key, v text)");
      stmt.execute("INSERT INTO t_crash VALUES (1, 'a')");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");



    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    int numTservers = miniCluster.getNumTServers();

    // Resolve tserver index 0's RPC HostAndPort deterministically.
    // getTabletServers() returns a ConcurrentHashMap whose iteration order
    // is unspecified, so we match by host against the ordered PG contact
    // points list. Both share the same hostname per tserver (different
    // ports: PG vs RPC).
    String tserver0Host = miniCluster.getPostgresContactPoints().get(0).getHostString();
    HostAndPort tserver0 = miniCluster.getTabletServers().keySet().stream()
        .filter(hp -> hp.getHost().equals(tserver0Host))
        .findFirst()
        .orElseThrow(() -> new IllegalStateException(
            "Could not find tserver for host " + tserver0Host));
    LOG.info("Killing tserver at {} (index 0, holds the slot lock)", tserver0);
    waitForAllTabletReplicasToBeVoters();
    miniCluster.killTabletServerOnHostPort(tserver0);

    miniCluster.startTServer(getTServerFlagsWithExclusiveLock());
    assertTrue(miniCluster.waitForTabletServers(numTservers));
    waitForTServerHeartbeat();

    // The advisory lock is tied to a session-level transaction on the killed
    // tserver. The transaction coordinator needs time to detect the dead
    // heartbeat and abort the transaction before the lock is released.
    final int maxAttempts = 30;
    final int sleepBetweenAttemptsMs = 2000;
    PGReplicationStream stream1 = null;
    Connection replConn1 = null;
    for (int attempt = 1; attempt <= maxAttempts; attempt++) {
      try {
        replConn1 = getConnectionBuilder().withTServer(1).replicationConnect();
        PGReplicationConnection replApi1 =
            replConn1.unwrap(PGConnection.class).getReplicationAPI();
        stream1 = replApi1.replicationStream()
            .logical()
            .withSlotName(slotName)
            .withStartPosition(LogSequenceNumber.valueOf(0L))
            .start();
        LOG.info("Successfully acquired slot after tserver crash on attempt {}", attempt);
        break;
      } catch (PSQLException e) {
        if (replConn1 != null) {
          replConn1.close();
          replConn1 = null;
        }
        if (attempt == maxAttempts) {
          throw e;
        }
        LOG.info("Attempt {} failed, retrying in {}ms: {}", attempt, sleepBetweenAttemptsMs,
                 e.getMessage());
        Thread.sleep(sleepBetweenAttemptsMs);
      }
    }
    assertNotNull("Expected to acquire slot after tserver crash", stream1);

    stream1.close();
    replConn1.close();
  }

  /**
   * Helper to verify that a publication with a specific {@code publish} option only streams the
   * expected DML operation types. Creates a table, publication, slot, performs one INSERT, UPDATE,
   * and DELETE, then asserts the stream contains only the allowed operations.
   */
  void testPublishFiltering(String publishOption, boolean expectInsert,
      boolean expectUpdate, boolean expectDelete, String pluginName) throws Exception {
    boolean isYbOutput = pluginName.equals(YB_OUTPUT_PLUGIN_NAME);
    String suffix = publishOption.replaceAll("[, ]+", "_") + "_" + pluginName;
    String tableName = "test_pub_filter_" + suffix;
    String pubName = "pub_filter_" + suffix;
    String slotName = "slot_filter_" + suffix;

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS " + tableName);
      stmt.execute("CREATE TABLE " + tableName + " (a int primary key, b text)");
      stmt.execute("ALTER TABLE " + tableName + " REPLICA IDENTITY "
          + (isYbOutput ? "CHANGE" : "FULL"));
      stmt.execute("CREATE PUBLICATION " + pubName + " FOR TABLE " + tableName
          + " WITH (publish = '" + publishOption + "')");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, pluginName);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (1, 'ins')");
      stmt.execute("UPDATE " + tableName + " SET b = 'upd' WHERE a = 1");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 1");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", pubName)
        .start();

    int publishedOps = (expectInsert ? 1 : 0) + (expectUpdate ? 1 : 0)
        + (expectDelete ? 1 : 0);
    int expectedCount = publishedOps * 3 + 1;

    List<PgOutputMessage> result = new ArrayList<>();
    result.addAll(receiveMessage(stream, expectedCount));

    List<PgOutputMessage> expectedResult = new ArrayList<>();
    boolean relationSent = false;

    PgOutputRelationMessage relation = PgOutputRelationMessage.CreateForComparison(
        "public", tableName, isYbOutput ? 'c' : 'f',
        Arrays.asList(
            PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25)));

    if (expectInsert) {
      expectedResult.add(
          PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
      if (!relationSent) {
        expectedResult.add(relation);
        relationSent = true;
      }
      expectedResult.add(PgOutputInsertMessage.CreateForComparison(
          new PgOutputMessageTuple((short) 2,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("ins")))));
      expectedResult.add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));
    }

    if (expectUpdate) {
      expectedResult.add(
          PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
      if (!relationSent) {
        expectedResult.add(relation);
        relationSent = true;
      }
      PgOutputMessageTuple updateOldTuple = isYbOutput ? null :
          new PgOutputMessageTuple((short) 2,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("ins")));
      expectedResult.add(PgOutputUpdateMessage.CreateForComparison(
          updateOldTuple,
          new PgOutputMessageTuple((short) 2,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("upd")))));
      expectedResult.add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));
    }

    if (expectDelete) {
      expectedResult.add(
          PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
      if (!relationSent) {
        expectedResult.add(relation);
        relationSent = true;
      }
      PgOutputMessageTuple deleteOldTuple = isYbOutput ?
          new PgOutputMessageTuple((short) 2,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnNull())) :
          new PgOutputMessageTuple((short) 2,
              Arrays.asList(
                  new PgOutputMessageTupleColumnValue("1"),
                  new PgOutputMessageTupleColumnValue("upd")));
      expectedResult.add(PgOutputDeleteMessage.CreateForComparison(
          isYbOutput, deleteOldTuple));
      expectedResult.add(PgOutputCommitMessage.CreateForComparison(
          LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));
    }

    assertEquals(expectedResult, result);
    stream.close();
  }

  @Test
  public void testPublishFilterInsertOnly() throws Exception {
    testPublishFiltering("insert",
        true /* expectInsert */, false /* expectUpdate */, false /* expectDelete */,
        YB_OUTPUT_PLUGIN_NAME);
    testPublishFiltering("insert",
        true /* expectInsert */, false /* expectUpdate */, false /* expectDelete */,
        PG_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void testPublishFilterUpdateOnly() throws Exception {
    testPublishFiltering("update",
        false /* expectInsert */, true /* expectUpdate */, false /* expectDelete */,
        YB_OUTPUT_PLUGIN_NAME);
    testPublishFiltering("update",
        false /* expectInsert */, true /* expectUpdate */, false /* expectDelete */,
        PG_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void testPublishFilterDeleteOnly() throws Exception {
    testPublishFiltering("delete",
        false /* expectInsert */, false /* expectUpdate */, true /* expectDelete */,
        YB_OUTPUT_PLUGIN_NAME);
    testPublishFiltering("delete",
        false /* expectInsert */, false /* expectUpdate */, true /* expectDelete */,
        PG_OUTPUT_PLUGIN_NAME);
  }

  @Test
  public void testAlterPublicationPublishOption() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String tableName = "test_alter_pub_filter";
    String pubName = "pub_alter_filter";
    String slotName = "slot_alter_filter";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS " + tableName);
      stmt.execute("CREATE TABLE " + tableName + " (a int primary key, b text)");
      stmt.execute("ALTER TABLE " + tableName + " REPLICA IDENTITY CHANGE");
      stmt.execute("CREATE PUBLICATION " + pubName + " FOR TABLE " + tableName);
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", pubName)
        .start();

    // Phase 1: Publication publishes all. Stream 1 insert, update and delete each.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (1, 'row1')");
      stmt.execute("UPDATE " + tableName + " SET b = 'upd1' WHERE a = 1");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 1");
    }

    PgOutputRelationMessage relation = PgOutputRelationMessage.CreateForComparison(
        "public", tableName, 'c',
        Arrays.asList(
            PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25)));

    // All 3 ops should be streamed: 10 messages.
    List<PgOutputMessage> phase1Result = new ArrayList<>();
    phase1Result.addAll(receiveMessage(stream, 10));

    List<PgOutputMessage> phase1Expected = new ArrayList<>();

    phase1Expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
    phase1Expected.add(relation);
    phase1Expected.add(PgOutputInsertMessage.CreateForComparison(
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("row1")))));
    phase1Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

    phase1Expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
    phase1Expected.add(PgOutputUpdateMessage.CreateForComparison(
        null,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("upd1")))));
    phase1Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

    phase1Expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
    phase1Expected.add(PgOutputDeleteMessage.CreateForComparison(true,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnNull()))));
    phase1Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

    assertEquals(phase1Expected, phase1Result);

    // ALTER PUBLICATION to only publish update and delete.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION " + pubName + " SET (publish = 'update, delete')");
    }

    // Phase 2: Perform 1 insert, update and delete each.
    // Only update and delete should be streamed.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (2, 'row2')");
      stmt.execute("UPDATE " + tableName + " SET b = 'upd2' WHERE a = 2");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 2");
    }

    // INSERT is filtered. RELATION is resent after cache invalidation. 7 messages.
    List<PgOutputMessage> phase2Result = new ArrayList<>();
    phase2Result.addAll(receiveMessage(stream, 7));

    List<PgOutputMessage> phase2Expected = new ArrayList<>();

    // The filtered INSERT consumed txn_id 5 (LSNs 0/B-0/D), so UPDATE starts at txn_id 6. With
    // transactional DDL, the ALTER PUBLICATION also takes a txn_id and 2 LSNs.
    phase2Expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/12" : "0/10"), txnDdl ? 7 : 6));
    phase2Expected.add(relation);
    phase2Expected.add(PgOutputUpdateMessage.CreateForComparison(
        null,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("upd2")))));
    phase2Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/12" : "0/10"),
        LogSequenceNumber.valueOf(txnDdl ? "0/13" : "0/11")));

    phase2Expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/15" : "0/13"), txnDdl ? 8 : 7));
    phase2Expected.add(PgOutputDeleteMessage.CreateForComparison(true,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnNull()))));
    phase2Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/15" : "0/13"),
        LogSequenceNumber.valueOf(txnDdl ? "0/16" : "0/14")));

    assertEquals(phase2Expected, phase2Result);
    stream.close();
  }

  @Test
  public void testAlterPublicationSetTable() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String t1 = "test_set_table_t1";
    String t2 = "test_set_table_t2";
    String pubName = "pub_set_table";
    String slotName = "slot_set_table";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS " + t1);
      stmt.execute("DROP TABLE IF EXISTS " + t2);
      stmt.execute("CREATE TABLE " + t1 + " (a int primary key, b text)");
      stmt.execute("CREATE TABLE " + t2 + " (a int primary key, b text)");
      stmt.execute("ALTER TABLE " + t1 + " REPLICA IDENTITY CHANGE");
      stmt.execute("ALTER TABLE " + t2 + " REPLICA IDENTITY CHANGE");
      stmt.execute("CREATE PUBLICATION " + pubName + " FOR TABLE " + t1);
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", pubName)
        .start();

    PgOutputRelationMessage relT1 = PgOutputRelationMessage.CreateForComparison(
        "public", t1, 'c',
        Arrays.asList(
            PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25)));
    PgOutputRelationMessage relT2 = PgOutputRelationMessage.CreateForComparison(
        "public", t2, 'c',
        Arrays.asList(
            PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25)));

    // Phase 1: publication is FOR TABLE t1. Write to both; only t1 is streamed (t2 filtered).
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + t1 + " VALUES (1, 't1a')");
      stmt.execute("INSERT INTO " + t2 + " VALUES (1, 't2a')");
    }

    // Only t1's insert is streamed: 4 messages.
    List<PgOutputMessage> phase1Result = new ArrayList<>();
    phase1Result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> phase1Expected = new ArrayList<>();
    phase1Expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
    phase1Expected.add(relT1);
    phase1Expected.add(PgOutputInsertMessage.CreateForComparison(
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("t1a")))));
    phase1Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

    assertEquals(phase1Expected, phase1Result);

    // Replace the publication's table set: drop t1, add t2.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION " + pubName + " SET TABLE " + t2);
    }

    // Phase 2: write to both again. Now only t2 is streamed (t1 filtered), with a fresh RELATION.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + t1 + " VALUES (2, 't1b')");
      stmt.execute("INSERT INTO " + t2 + " VALUES (2, 't2b')");
    }

    List<PgOutputMessage> phase2Result = new ArrayList<>();
    phase2Result.addAll(receiveMessage(stream, 4));

    List<PgOutputMessage> phase2Expected = new ArrayList<>();
    phase2Expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/9" : "0/7"), txnDdl ? 4 : 3));
    phase2Expected.add(relT2);
    phase2Expected.add(PgOutputInsertMessage.CreateForComparison(
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("t2b")))));
    phase2Expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/9" : "0/7"),
        LogSequenceNumber.valueOf(txnDdl ? "0/A" : "0/8")));

    assertEquals(phase2Expected, phase2Result);
    stream.close();
  }

  @Test
  public void testMultipleAlterPublicationLaggedStream() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    String tableName = "test_multi_alter_lag";
    String pubName = "pub_multi_alter_lag";
    String slotName = "slot_multi_alter_lag";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS " + tableName);
      stmt.execute("CREATE TABLE " + tableName + " (a int primary key, b text)");
      stmt.execute("ALTER TABLE " + tableName + " REPLICA IDENTITY CHANGE");
      stmt.execute("CREATE PUBLICATION " + pubName + " FOR TABLE " + tableName);
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    // Batch 1: publication = ALL (insert, update, delete).
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (1, 'b1_ins')");
      stmt.execute("UPDATE " + tableName + " SET b = 'b1_upd' WHERE a = 1");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 1");
    }

    // ALTER to publish = 'update' only.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION " + pubName + " SET (publish = 'update')");
    }

    // Batch 2: only UPDATE should be streamed.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (2, 'b2_ins')");
      stmt.execute("UPDATE " + tableName + " SET b = 'b2_upd' WHERE a = 2");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 2");
    }

    // ALTER to publish = 'insert' only.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION " + pubName + " SET (publish = 'insert')");
    }

    // Batch 3: only INSERT should be streamed.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (3, 'b3_ins')");
      stmt.execute("UPDATE " + tableName + " SET b = 'b3_upd' WHERE a = 3");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 3");
    }

    // ALTER to publish = 'delete' only.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION " + pubName + " SET (publish = 'delete')");
    }

    // Batch 4: only DELETE should be streamed.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO " + tableName + " VALUES (4, 'b4_ins')");
      stmt.execute("UPDATE " + tableName + " SET b = 'b4_upd' WHERE a = 4");
      stmt.execute("DELETE FROM " + tableName + " WHERE a = 4");
    }

    // Start the stream AFTER all DMLs and ALTERs -- lagged consumer.
    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", pubName)
        .start();

    PgOutputRelationMessage relation = PgOutputRelationMessage.CreateForComparison(
        "public", tableName, 'c',
        Arrays.asList(
            PgOutputRelationMessageColumn.CreateForComparison("a", 23),
            PgOutputRelationMessageColumn.CreateForComparison("b", 25)));

    /*
     * Expected messages (without transactional DDL, ALTER does not consume LSN/txn_id space; with
     * it, each ALTER takes a txn_id and 2 LSNs, so the txn ids below shift by one per earlier
     * ALTER):
     *
     * Batch 1 (ALL): txns 2,3,4 -- INSERT + UPDATE + DELETE.
     *   begin, relation, insert, commit,
     *   begin, update, commit,
     *   begin, delete, commit  -> 10 messages
     *
     * Batch 2 (UPDATE only): txns 5(filtered),6(streamed),7(filtered).
     *   begin, relation, update, commit  -> 4 messages
     *
     * Batch 3 (INSERT only): txns 8(streamed),9(filtered),10(filtered).
     *   begin, relation, insert, commit  -> 4 messages
     *
     * Batch 4 (DELETE only): txns 11(filtered),12(filtered),13(streamed).
     *   begin, relation, delete, commit  -> 4 messages
     *
     * Total = 22 messages.
     */
    List<PgOutputMessage> result = new ArrayList<>();
    result.addAll(receiveMessage(stream, 22));

    List<PgOutputMessage> expected = new ArrayList<>();

    // -- Batch 1: ALL ops streamed (txns 2, 3, 4) --

    // INSERT (txn 2)
    expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/4"), 2));
    expected.add(relation);
    expected.add(PgOutputInsertMessage.CreateForComparison(
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("b1_ins")))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/4"), LogSequenceNumber.valueOf("0/5")));

    // UPDATE (txn 3)
    expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/7"), 3));
    expected.add(PgOutputUpdateMessage.CreateForComparison(
        null,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("b1_upd")))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/7"), LogSequenceNumber.valueOf("0/8")));

    // DELETE (txn 4)
    expected.add(
        PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/A"), 4));
    expected.add(PgOutputDeleteMessage.CreateForComparison(true,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnNull()))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf("0/A"), LogSequenceNumber.valueOf("0/B")));

    // -- Batch 2: publish='update'; INSERT(txn 5) filtered, UPDATE(txn 6) streamed,
    //    DELETE(txn 7) filtered --
    expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/12" : "0/10"), txnDdl ? 7 : 6));
    expected.add(relation);
    expected.add(PgOutputUpdateMessage.CreateForComparison(
        null,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("b2_upd")))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/12" : "0/10"),
        LogSequenceNumber.valueOf(txnDdl ? "0/13" : "0/11")));

    // -- Batch 3: publish='insert'; INSERT(txn 8) streamed, UPDATE(txn 9) filtered,
    //    DELETE(txn 10) filtered --
    expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/1A" : "0/16"), txnDdl ? 10 : 8));
    expected.add(relation);
    expected.add(PgOutputInsertMessage.CreateForComparison(
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("b3_ins")))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/1A" : "0/16"),
        LogSequenceNumber.valueOf(txnDdl ? "0/1B" : "0/17")));

    // -- Batch 4: publish='delete'; INSERT(txn 11) filtered, UPDATE(txn 12) filtered,
    //    DELETE(txn 13) streamed --
    expected.add(
        PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/2B" : "0/25"), txnDdl ? 16 : 13));
    expected.add(relation);
    expected.add(PgOutputDeleteMessage.CreateForComparison(true,
        new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("4"),
                new PgOutputMessageTupleColumnNull()))));
    expected.add(PgOutputCommitMessage.CreateForComparison(
        LogSequenceNumber.valueOf(txnDdl ? "0/2B" : "0/25"),
        LogSequenceNumber.valueOf(txnDdl ? "0/2C" : "0/26")));

    assertEquals(expected, result);
    stream.close();
  }

  @Test
  public void testPublicationListEvolutionForColocatedTables() throws Exception {
    final boolean txnDdl = isTransactionalDdlEnabled();
    setFlagsForDynamicTablesTest(getTServerFlags(), getMasterFlags(),
        false /* usePubRefresh */, false /* streamTablesWithoutPrimaryKey */);

    String slotName = "test_pub_list_evolution_colocated_slot";

    try (Statement stmt = connection.createStatement()) {
      stmt.executeUpdate("DROP DATABASE IF EXISTS col_db");
      stmt.executeUpdate("CREATE DATABASE col_db WITH colocation = true");
    }

    Connection colConn = getConnectionBuilder().withDatabase("col_db").connect();
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text) WITH (COLOCATED = true)");
      stmt.execute("CREATE TABLE t2 (a int primary key, b text) WITH (COLOCATED = true)");
      stmt.execute("CREATE TABLE t3 (a int primary key, b text) WITH (COLOCATED = true)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1, t2");
    }

    Connection replConn =
        getConnectionBuilder().withDatabase("col_db").withTServer(0).replicationConnect();
    PGReplicationConnection replConnection =
        replConn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, slotName, YB_OUTPUT_PLUGIN_NAME);

    // Txn 1: Write to all three tables. Only t1 and t2 are in the publication.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (1, 'abc')");
      stmt.execute("INSERT INTO t2 VALUES (1, 'def')");
      stmt.execute("INSERT INTO t3 VALUES (1, 'ghi')");
      stmt.execute("COMMIT");
    }

    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("ALTER PUBLICATION pub DROP TABLE t2");
    }

    // Txn 2: Write to all three tables. Only t1 is in the publication.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (2, 'jkl')");
      stmt.execute("INSERT INTO t2 VALUES (2, 'mno')");
      stmt.execute("INSERT INTO t3 VALUES (2, 'pqr')");
      stmt.execute("COMMIT");
    }

    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("ALTER PUBLICATION pub ADD TABLE t3");
    }

    // Txn 3: Write to all three tables. t1 and t3 are in the publication.
    try (Statement stmt = colConn.createStatement()) {
      stmt.execute("BEGIN");
      stmt.execute("INSERT INTO t1 VALUES (3, 'stu')");
      stmt.execute("INSERT INTO t2 VALUES (3, 'vwx')");
      stmt.execute("INSERT INTO t3 VALUES (3, 'yza')");
      stmt.execute("COMMIT");
    }

    PGReplicationStream stream = replConnection.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub")
        .start();

    List<PgOutputMessage> result = new ArrayList<PgOutputMessage>();
    // 6 from txn 1 (t1 + t2), 4 from txn 2 (t1 only, with RELATION re-sent),
    // 6 from txn 3 (t1 + t3, with RELATION re-sent for t1).
    // ALTER PUBLICATION ADD/DROP TABLE triggers syscache invalidation callbacks which cause
    // pgoutput to re-send RELATION messages for all tables. This matches PG behavior (verified
    // on vanilla PG15).
    result.addAll(receiveMessage(stream, 16));

    List<PgOutputMessage> expectedResult = new ArrayList<PgOutputMessage>() {
      {
        // Txn 1: t1 and t2 inserts streamed.
        add(PgOutputBeginMessage.CreateForComparison(LogSequenceNumber.valueOf("0/6"), 2));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("abc")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t2", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("1"),
                new PgOutputMessageTupleColumnValue("def")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf("0/6"), LogSequenceNumber.valueOf("0/7")));

        // Txn 2: only t1 insert streamed (t2 dropped from pub, t3 not yet added).
        // RELATION re-sent for t1 after ALTER PUBLICATION DROP TABLE t2.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/B"), txnDdl ? 4 : 3));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("2"),
                new PgOutputMessageTupleColumnValue("jkl")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/D" : "0/B"),
            LogSequenceNumber.valueOf(txnDdl ? "0/E" : "0/C")));

        // Txn 3: t1 and t3 inserts streamed (t2 still not in pub, t3 added).
        // RELATION re-sent for t1 after ALTER PUBLICATION ADD TABLE t3.
        add(PgOutputBeginMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/14" : "0/10"), txnDdl ? 6 : 4));
        add(PgOutputRelationMessage.CreateForComparison("public", "t1", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("stu")))));
        add(PgOutputRelationMessage.CreateForComparison("public", "t3", 'c',
            Arrays.asList(PgOutputRelationMessageColumn.CreateForComparison("a", 23),
                PgOutputRelationMessageColumn.CreateForComparison("b", 25))));
        add(PgOutputInsertMessage.CreateForComparison(new PgOutputMessageTuple((short) 2,
            Arrays.asList(
                new PgOutputMessageTupleColumnValue("3"),
                new PgOutputMessageTupleColumnValue("yza")))));
        add(PgOutputCommitMessage.CreateForComparison(
            LogSequenceNumber.valueOf(txnDdl ? "0/14" : "0/10"),
            LogSequenceNumber.valueOf(txnDdl ? "0/15" : "0/11")));
      }
    };
    assertEquals(expectedResult, result);

    stream.close();
    colConn.close();
    replConn.close();
  }

  @Test
  public void testDropReplicationSlotWaitWalsender() throws Exception {
    restartClusterWithFlags(getMasterFlags(), getTServerFlagsWithExclusiveLock());

    String slotName = "drop_slot_wait_test";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_drop_wait");
      stmt.execute("CREATE TABLE t_drop_wait(k int primary key, v text)");
      stmt.execute("INSERT INTO t_drop_wait VALUES (1, 'a')");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");
    assertReplicationSlotExists(slotName, true);

    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    // Without WAIT, the drop must fail immediately since the slot lock is
    // held by the active walsender on tserver 0.
    Connection replConn1 = getConnectionBuilder().withTServer(1).replicationConnect();
    boolean exceptionThrown = false;
    try (Statement stmt = replConn1.createStatement()) {
      stmt.execute("DROP_REPLICATION_SLOT " + slotName);
    } catch (PSQLException e) {
      exceptionThrown = true;
      String expectedErrorMessage = "could not acquire replication slot";
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    } finally {
      replConn1.close();
    }
    assertTrue("Expected DROP_REPLICATION_SLOT without WAIT to fail for an in-use slot",
        exceptionThrown);
    assertReplicationSlotExists(slotName, true);

    // With WAIT, the drop must block until the slot is released.
    AtomicReference<Exception> dropError = new AtomicReference<>();
    Thread dropThread = new Thread(() -> {
      try (Connection replConn2 = getConnectionBuilder().withTServer(1).replicationConnect();
           Statement stmt = replConn2.createStatement()) {
        stmt.execute("DROP_REPLICATION_SLOT " + slotName + " WAIT");
      } catch (Exception e) {
        dropError.set(e);
      }
    });
    dropThread.start();

    // Verify the drop is still blocked while the slot is in use.
    Thread.sleep(5000);
    assertTrue("Expected DROP_REPLICATION_SLOT ... WAIT to block while the slot is in use",
        dropThread.isAlive());
    assertReplicationSlotExists(slotName, true);

    // Release the slot; the blocked drop should now finish.
    stream0.close();
    replConn0.close();

    dropThread.join(60000);
    assertFalse("Expected DROP_REPLICATION_SLOT ... WAIT to complete after the slot was released",
        dropThread.isAlive());
    if (dropError.get() != null) {
      throw new AssertionError("DROP_REPLICATION_SLOT ... WAIT failed", dropError.get());
    }
    assertReplicationSlotExists(slotName, false);
  }

  @Test
  public void testDropReplicationSlotWaitRequiresExclusiveLock() throws Exception {
    // Without yb_enable_replication_slot_exclusive_lock, WAIT must be rejected.
    restartClusterWithFlags(getMasterFlags(), getTServerFlags());

    String slotName = "drop_slot_wait_no_lock_test";

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");
    assertReplicationSlotExists(slotName, true);

    boolean exceptionThrown = false;
    try (Statement stmt = replConn0.createStatement()) {
      stmt.execute("DROP_REPLICATION_SLOT " + slotName + " WAIT");
    } catch (PSQLException e) {
      exceptionThrown = true;
      String expectedErrorMessage = "waiting for a replication slot is not yet supported";
      if (StringUtils.containsIgnoreCase(e.getMessage(), expectedErrorMessage)) {
        LOG.info("Expected exception", e);
      } else {
        fail(String.format("Unexpected Error Message. Got: '%s', Expected to contain: '%s'",
            e.getMessage(), expectedErrorMessage));
      }
    }
    assertTrue("Expected DROP_REPLICATION_SLOT ... WAIT to fail when the exclusive slot lock"
        + " is disabled", exceptionThrown);
    assertReplicationSlotExists(slotName, true);

    // Cleanup: a plain drop still works.
    Connection replConn1 = getConnectionBuilder().withTServer(0).replicationConnect();
    replConn1.unwrap(PGConnection.class).getReplicationAPI().dropReplicationSlot(slotName);
    assertReplicationSlotExists(slotName, false);
    replConn1.close();
    replConn0.close();
  }

  @Test
  public void testDropReplicationSlotWaitRetriesAcrossRpcTimeout() throws Exception {
    // Verify that DROP_REPLICATION_SLOT ... WAIT keeps waiting even after the advisory-lock
    // RPC deadline expires.  We force a short RPC deadline by setting
    // ysql_client_read_write_timeout_ms to 5 seconds, then hold the slot alive for longer than
    // that before releasing it.  The drop must succeed rather than failing with a timeout error.
    Map<String, String> tserverFlags = getTServerFlagsWithExclusiveLock();
    tserverFlags.put("ysql_client_read_write_timeout_ms", "5000");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    String slotName = "drop_slot_wait_retry_test";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_drop_wait_retry");
      stmt.execute("CREATE TABLE t_drop_wait_retry(k int primary key, v text)");
      stmt.execute("INSERT INTO t_drop_wait_retry VALUES (1, 'a')");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");
    assertReplicationSlotExists(slotName, true);

    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    // Start the WAIT drop on a different tserver while the slot is held.
    AtomicReference<Exception> dropError = new AtomicReference<>();
    Thread dropThread = new Thread(() -> {
      try (Connection replConn1 = getConnectionBuilder().withTServer(1).replicationConnect();
           Statement stmt = replConn1.createStatement()) {
        stmt.execute("DROP_REPLICATION_SLOT " + slotName + " WAIT");
      } catch (Exception e) {
        dropError.set(e);
      }
    });
    dropThread.start();

    // Hold the slot alive for longer than the 5-second RPC timeout so that the first
    // advisory-lock acquire RPC definitely times out.  The retry loop must issue a new
    // acquire and eventually succeed.
    Thread.sleep(15000);
    assertTrue("DROP_REPLICATION_SLOT ... WAIT must still be blocked after the first RPC timeout",
        dropThread.isAlive());
    assertReplicationSlotExists(slotName, true);

    // Release the slot; the retrying drop must now complete.
    stream0.close();
    replConn0.close();

    dropThread.join(30000);
    assertFalse("DROP_REPLICATION_SLOT ... WAIT must complete after the slot is released",
        dropThread.isAlive());
    if (dropError.get() != null) {
      throw new AssertionError("DROP_REPLICATION_SLOT ... WAIT failed unexpectedly",
          dropError.get());
    }
    assertReplicationSlotExists(slotName, false);
  }

  @Test
  public void testDropReplicationSlotWaitMaxRetriesGuc() throws Exception {
    // Verify that yb_replication_slot_wait_max_retries caps the retry loop: when set to 2,
    // DROP_REPLICATION_SLOT ... WAIT must fail with LOCK_NOT_AVAILABLE after 2 RPC timeouts
    // rather than blocking indefinitely.
    Map<String, String> tserverFlags = getTServerFlagsWithExclusiveLock();
    tserverFlags.put("ysql_client_read_write_timeout_ms", "5000");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    String slotName = "drop_slot_wait_max_retries_test";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t_drop_wait_maxretries");
      stmt.execute("CREATE TABLE t_drop_wait_maxretries(k int primary key, v text)");
      stmt.execute("INSERT INTO t_drop_wait_maxretries VALUES (1, 'a')");
    }

    Connection replConn0 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replApi0 =
        replConn0.unwrap(PGConnection.class).getReplicationAPI();

    createSlot(replApi0, slotName, "test_decoding");
    assertReplicationSlotExists(slotName, true);

    PGReplicationStream stream0 = replApi0.replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .start();

    // Set max retries to 2 on tserver 1 and issue DROP WAIT from there.
    // The slot remains held by tserver 0 throughout, so the drop must hit the cap and fail.
    AtomicReference<Exception> dropError = new AtomicReference<>();
    Thread dropThread = new Thread(() -> {
      try (Connection replConn1 = getConnectionBuilder().withTServer(1).replicationConnect();
           Statement stmt = replConn1.createStatement()) {
        stmt.execute("SET yb_replication_slot_wait_max_retries = 2");
        stmt.execute("DROP_REPLICATION_SLOT " + slotName + " WAIT");
      } catch (Exception e) {
        dropError.set(e);
      }
    });
    dropThread.start();

    // 2 retries x ~7s each + some margin: the drop must have exited by 30s.
    dropThread.join(30000);
    assertFalse("DROP_REPLICATION_SLOT ... WAIT must exit after hitting max retries",
        dropThread.isAlive());

    // The drop must have failed, not succeeded.
    Exception err = dropError.get();
    assertNotNull("Expected DROP_REPLICATION_SLOT ... WAIT to fail when max retries is reached",
        err);
    String expectedMsg = "timed out waiting for replication slot";
    assertTrue(
        String.format("Expected error to contain '%s', got: '%s'", expectedMsg, err.getMessage()),
        StringUtils.containsIgnoreCase(err.getMessage(), expectedMsg));

    // Slot must still exist because the drop failed.
    assertReplicationSlotExists(slotName, true);

    // Cleanup.
    stream0.close();
    replConn0.close();
    Connection cleanupConn = getConnectionBuilder().withTServer(0).replicationConnect();
    cleanupConn.unwrap(PGConnection.class).getReplicationAPI().dropReplicationSlot(slotName);
    cleanupConn.close();
    assertReplicationSlotExists(slotName, false);
  }

  @Test
  public void testHybridTimeKeepAliveAutoFlushCausesDataLoss() throws Exception {
    final int kSmallRows = 10;
    final int kLargeRows = 1200;

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("DROP TABLE IF EXISTS t");
      stmt.execute("CREATE TABLE t (k int PRIMARY KEY, v int) SPLIT INTO 1 TABLETS");
      stmt.execute("ALTER TABLE t REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t");
      stmt.execute("SELECT pg_create_logical_replication_slot("
          + "'slot', 'pgoutput', false, false, false, 'HYBRID_TIME')");
      stmt.execute("INSERT INTO t SELECT i, i FROM generate_series(1, 10) i");
      stmt.execute("INSERT INTO t SELECT i, i FROM generate_series(100, 1299) i");
    }

    Connection c1 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream s1 = openStream(c1, "slot", "pub", 3000);
    List<PgOutputMessage> txn1 = receiveMessage(s1, kSmallRows + 3);
    assertEquals(kSmallRows,
        (int) txn1.stream().filter(m -> m instanceof PgOutputInsertMessage).count());
    LogSequenceNumber afterTxn1 = s1.getLastReceiveLSN();
    s1.setFlushedLSN(afterTxn1);
    s1.forceUpdateStatus();
    s1.close();
    c1.close();

    // txn2: Wait for the driver's auto flush, transmit it, then disconnect mid delivery.
    Connection c2 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream s2 = openStream(c2, "slot", "pub", 3000);
    long deadline = System.currentTimeMillis() + 60_000L * kMultiplier;
    // A keep alive echoing the slot's confirmed_flush is harmless, only an
    // auto flush past txn1 proves an undelivered transaction was acked.
    while (s2.getLastFlushedLSN().asLong() <= afterTxn1.asLong()) {
      assertTrue("timed out waiting for the keep alive auto flush past txn1",
          System.currentTimeMillis() < deadline);
      if (s2.readPending() == null) {
        Thread.sleep(50);
      }
    }
    for (int i = 0; i < 15; i++) {
      s2.forceUpdateStatus();
      Thread.sleep(200);
    }
    s2.close();
    c2.close();

    // txn3: committed after the disconnect.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t SELECT i, i FROM generate_series(5000, 5009) i");
    }

    Connection c3 = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream s3 = openStream(c3, "slot", "pub", 3000);
    int received = drainInserts(s3, System.currentTimeMillis() + 60_000L * kMultiplier);
    s3.close();
    c3.close();

    assertEquals("txn2 must be re-streamed after the disconnect, losing it means the keep alive"
        + " auto flush acked an undelivered transaction", kLargeRows + kSmallRows, received);
  }

  private void addConcurrentDdlFlags(Map<String, String> flags) {
    toggleDDLMode(flags, /* useLegacy */ false);
    flags.put("ysql_yb_enable_global_object_locking_infra", "true");
  }

  @Test
  public void testOrdinarySqlOnReplicationConnectionSeesConcurrentDdl() throws Exception {
    Map<String, String> tserverFlags = getTServerFlags();
    addConcurrentDdlFlags(tserverFlags);
    Map<String, String> masterFlags = getMasterFlags();
    addConcurrentDdlFlags(masterFlags);

    restartClusterWithFlags(masterFlags, tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE live_ctx_control (a int primary key, b text)");
      stmt.execute("CREATE TABLE live_ctx_repl (a int primary key, b text)");
    }

    // Control: a regular backend must see the concurrently added column.
    try (Connection regularConn = getConnectionBuilder().withTServer(0).connect()) {
      assertSeesConcurrentlyAddedColumn(regularConn, "live_ctx_control", "regular connection");
    }

    // The same sequence on a replication connection must behave identically.
    // With the am_walsender-only guard the refresh is skipped here, so the
    // session either does not see newcol or fails with a catalog version
    // mismatch.
    try (Connection replConn = getConnectionBuilder().withTServer(0).replicationConnect()) {
      assertSeesConcurrentlyAddedColumn(replConn, "live_ctx_repl", "replication connection");
    }
  }

  private void assertSeesConcurrentlyAddedColumn(Connection conn, String table, String what)
      throws Exception {
    try (Statement stmt = conn.createStatement()) {
      // Warm this session's relcache/catcache entry for `table` at the current
      // catalog version, outside any transaction.
      stmt.execute("SELECT * FROM " + table);

      // Open a transaction WITHOUT touching `table`, so the DDL below is not
      // blocked waiting on an AccessShareLock held by this session.
      stmt.execute("BEGIN");
      stmt.execute("SELECT 1");

      // Concurrent DDL from a separate session; commits while the transaction
      // above is still open.
      try (Statement ddl = connection.createStatement()) {
        ddl.execute("ALTER TABLE " + table + " ADD COLUMN newcol int");
      }

      // First touch of `table` inside the open transaction.
      boolean found = false;
      try {
        ResultSetMetaData md = stmt.executeQuery("SELECT * FROM " + table).getMetaData();
        for (int i = 1; i <= md.getColumnCount(); i++) {
          if ("newcol".equalsIgnoreCase(md.getColumnName(i))) {
            found = true;
            break;
          }
        }
      } catch (PSQLException e) {
        fail(String.format(
            "%s: reading %s after a concurrent ALTER TABLE failed instead of picking up the "
            + "new schema. This is the catalog cache refresh being skipped. Error: %s",
            what, table, e.getMessage()));
      }

      assertTrue(String.format(
          "%s: column newcol added by a concurrent ALTER TABLE was not visible on the first "
          + "access to %s inside an open transaction; the session is running on a stale "
          + "catalog cache.", what, table), found);

      stmt.execute("COMMIT");
    }
  }

  /*
   * Checks that the walsender streams when the publication does not exist at the read time
   * InitVirtualWal uses: with yb_ignore_read_time_in_walsender set, it reads the publication as of
   * now.
   *
   * This mimics the state the walsender is left in after a YSQL major version upgrade, but reaches
   * it through a different condition: creating the publication after the slot, rather than
   * rebuilding the catalog. This ordering is test only though. In a real deployment the publication
   * must exist before the slot, or START_REPLICATION fails with publication not found. The test
   * avoids that only by setting yb_ignore_read_time_in_walsender, which the connector sets only
   * during a major version upgrade.
   */
  @Test
  public void testPublicationCreatedAfterSlot() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (a int primary key, b text)");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();

    /* The slot is created first, so consistent snapshot time predates the publication. */
    createSlot(replConnection, "test_slot", YB_OUTPUT_PLUGIN_NAME);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
      stmt.execute("INSERT INTO t1 VALUES (1, 'hello')");
    }

    try (Statement stmt = conn.createStatement()) {
      /* Set by the connector for the duration of a YSQL major version upgrade. */
      stmt.execute("SET yb_ignore_read_time_in_walsender = true");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_slot")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("proto_version", 1)
                                     .withSlotOption("publication_names", "pub")
                                     .start();

    /* BEGIN, RELATION, INSERT and COMMIT, in some order. */
    List<PgOutputMessage> result = receiveMessage(stream, 4);
    int inserts = 0;
    for (PgOutputMessage message : result) {
      if (message instanceof PgOutputInsertMessage) {
        inserts++;
      }
    }
    assertEquals("The inserted row must be streamed", 1, inserts);

    stream.close();
    conn.close();
  }

  // The master leaves the yb_xcluster_ddl_replication tables out of every CDC stream, so a slot
  // that covers all tables streams only once its walsender leaves them out of its table list too.
  @Test
  public void slotSkipsXClusterDdlReplicationTablesCreatedBeforeIt() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION yb_xcluster_ddl_replication");
      stmt.execute("CREATE TABLE t1 (id int primary key)");
      stmt.execute("CREATE TABLE yb_xcluster_ddl_replication.t2 (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
      assertQuery(stmt, "SELECT schemaname, tablename FROM pg_publication_tables ORDER BY 1, 2",
          new Row("public", "t1"), new Row("yb_xcluster_ddl_replication", "t2"));
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "test_decoding_slot", "test_decoding");
    createSlot(replConnection, "yboutput_slot", YB_OUTPUT_PLUGIN_NAME);

    // The walsender asks the master for every table in its list, so the list must equal the user
    // tables in each slot's stream. The stream also holds the catalog tables that CDC polls.
    Set<String> walsenderTables;
    List<Row> slots;
    try (Statement stmt = connection.createStatement()) {
      walsenderTables = getRowList(stmt,
          "SELECT schemaname || '.' || tablename FROM pg_publication_tables").stream()
          .map(row -> row.getString(0))
          .collect(Collectors.toSet());
      slots = getRowList(stmt, "SELECT slot_name, yb_stream_id FROM pg_replication_slots");
    }
    assertEquals(2, slots.size());
    Map<String, String> userTableNamesById = new HashMap<>();
    for (TableInfo table :
        miniCluster.getClient().getTablesList(null, false, null).getTableInfoList()) {
      if (table.getRelationType() == RelationType.USER_TABLE_RELATION) {
        userTableNamesById.put(
            table.getId().toStringUtf8(), table.getPgschemaName() + "." + table.getName());
      }
    }
    for (Row slot : slots) {
      Set<String> streamTables = miniCluster.getClient().getDBStreamInfo(slot.getString(1))
          .getTableInfoList().stream()
          .map(table -> userTableNamesById.get(table.getTableId().toStringUtf8()))
          .filter(Objects::nonNull)
          .collect(Collectors.toSet());
      assertEquals(slot.getString(0), walsenderTables, streamTables);
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (1)");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_decoding_slot")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .start();
    assertEquals(Arrays.asList("BEGIN", "table public.t1: INSERT: id[integer]:1", "COMMIT"),
        receiveStringMessages(stream, 3));
    stream.close();
    conn.close();

    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    stream = openStream(conn, "yboutput_slot", "pub", 0);
    /* BEGIN, RELATION, INSERT and COMMIT. */
    assertTrue(receiveMessage(stream, 4).contains(PgOutputInsertMessage.Create("1")));
    stream.close();
    conn.close();
  }

  // Adding a database to xCluster creates the extension while its slots stream.
  @Test
  public void slotSkipsXClusterDdlReplicationTablesCreatedWhileStreaming() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR ALL TABLES");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationConnection replConnection = conn.unwrap(PGConnection.class).getReplicationAPI();
    createSlot(replConnection, "test_decoding_slot", "test_decoding");
    createSlot(replConnection, "yboutput_slot", YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (1)");
    }

    PGReplicationStream stream = replConnection.replicationStream()
                                     .logical()
                                     .withSlotName("test_decoding_slot")
                                     .withStartPosition(LogSequenceNumber.valueOf(0L))
                                     .withSlotOption("include-xids", false)
                                     .withSlotOption("skip-empty-xacts", true)
                                     .start();
    assertEquals(Arrays.asList("BEGIN", "table public.t1: INSERT: id[integer]:1", "COMMIT"),
        receiveStringMessages(stream, 3));
    Connection pubConn = getConnectionBuilder().withTServer(0).replicationConnect();
    PGReplicationStream pubStream = openStream(pubConn, "yboutput_slot", "pub", 0);
    /* BEGIN, RELATION, INSERT and COMMIT. */
    assertTrue(receiveMessage(pubStream, 4).contains(PgOutputInsertMessage.Create("1")));

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION yb_xcluster_ddl_replication");
      stmt.execute("INSERT INTO t1 VALUES (2)");
    }
    assertEquals(Arrays.asList("BEGIN", "table public.t1: INSERT: id[integer]:2", "COMMIT"),
        receiveStringMessages(stream, 3));
    /* BEGIN, INSERT and COMMIT, as RELATION for t1 was already sent. */
    assertTrue(receiveMessage(pubStream, 3).contains(PgOutputInsertMessage.Create("2")));
    stream.close();
    conn.close();
    pubStream.close();
    pubConn.close();
  }

  // Slots also leave these tables out when a publication lists them explicitly, whether they are
  // listed on CREATE PUBLICATION or added with ALTER PUBLICATION while the slot streams.
  @Test
  public void slotSkipsXClusterDdlReplicationTablesListedInPublication() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE EXTENSION yb_xcluster_ddl_replication");
      stmt.execute("CREATE TABLE t1 (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1, yb_xcluster_ddl_replication.ddl_queue");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    createSlot(conn.unwrap(PGConnection.class).getReplicationAPI(), "test_slot",
        YB_OUTPUT_PLUGIN_NAME);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (1)");
    }

    PGReplicationStream stream = openStream(conn, "test_slot", "pub", 0);
    /* BEGIN, RELATION, INSERT and COMMIT. */
    assertTrue(receiveMessage(stream, 4).contains(PgOutputInsertMessage.Create("1")));

    try (Statement stmt = connection.createStatement()) {
      stmt.execute(
          "ALTER PUBLICATION pub ADD TABLE yb_xcluster_ddl_replication.replicated_ddls");
      stmt.execute("INSERT INTO t1 VALUES (2)");
    }
    /* BEGIN, RELATION, INSERT and COMMIT, as the publication change resends RELATION. */
    assertTrue(receiveMessage(stream, 4).contains(PgOutputInsertMessage.Create("2")));
    stream.close();
    conn.close();
  }

  /**
   * On a HYBRID_TIME slot a keepalive's position follows the virtual WAL's safe time: it keeps
   * moving while nothing is written, with nothing acknowledged, which is what a subscriber needs
   * to make progress against an idle publisher, and no record streamed after it commits at or
   * below it.
   */
  @Test
  public void testHybridTimeKeepaliveCarriesSafeTime() throws Exception {
    final String slotName = "keepalive_ht_slot";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_keepalive (a int PRIMARY KEY, b text)");
      // pgoutput does not support YB's default replica identity, CHANGE.
      stmt.execute("ALTER TABLE t_keepalive REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub_keepalive FOR TABLE t_keepalive");
      stmt.execute("SELECT pg_create_logical_replication_slot("
          + "'" + slotName + "', 'pgoutput', false, false, false, 'HYBRID_TIME')");
      stmt.execute("INSERT INTO t_keepalive VALUES (1, 'before')");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    try (Statement stmt = conn.createStatement()) {
      // The walsender pings every wal_sender_timeout / 2 without a reply from the client.
      stmt.execute("SET wal_sender_timeout = 2000");
    }
    PGReplicationStream stream = conn.unwrap(PGConnection.class).getReplicationAPI()
        .replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub_keepalive")
        .withStatusInterval(60, TimeUnit.SECONDS)
        .start();

    // BEGIN, RELATION, INSERT, COMMIT.
    receiveMessage(stream, 4);
    long afterFirstTxn = stream.getLastReceiveLSN().asLong();
    assertTrue("a HYBRID_TIME slot's position is a hybrid time: " + afterFirstTxn,
        afterFirstTxn > (1L << 40));

    // Nothing is written or acknowledged from here on, so only keepalives can move the position,
    // and past a publisher hybrid time read now only if they carry the safe time.
    long publisherNow;
    try (Statement stmt = connection.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT yb_get_current_hybrid_time_lsn()")) {
      assertTrue(rs.next());
      publisherNow = rs.getLong(1);
    }
    long lastKeepalive = afterFirstTxn;
    long deadline = System.currentTimeMillis() + 10_000L * kMultiplier;
    while (lastKeepalive <= publisherNow) {
      assertTrue(String.format("keepalives did not pass the publisher's hybrid time %d: at %d",
                               publisherNow, lastKeepalive),
                 System.currentTimeMillis() < deadline);
      assertNull("nothing was written", stream.readPending());
      long position = stream.getLastReceiveLSN().asLong();
      assertTrue(String.format("keepalive position went back from %d to %d",
                               lastKeepalive, position),
                 position >= lastKeepalive);
      lastKeepalive = position;
      Thread.sleep(100);
    }
    // The next transaction commits after every keepalive sent before it.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t_keepalive VALUES (2, 'after')");
    }
    ByteBuffer begin = readReplying(stream);
    assertEquals('B', (char) begin.array()[begin.arrayOffset()]);
    long beginLsn = stream.getLastReceiveLSN().asLong();
    assertTrue(String.format("BEGIN at %d is not past the keepalive at %d",
                             beginLsn, lastKeepalive),
               beginLsn > lastKeepalive);
    // INSERT, then COMMIT; RELATION went with the first transaction.
    readReplying(stream);
    ByteBuffer commit = readReplying(stream);
    assertEquals('C', (char) commit.array()[commit.arrayOffset()]);

    stream.close();
    conn.close();
  }

  /**
   * cdcsdk_update_restart_time_when_nothing_to_stream is a runtime flag. Turned off on a live
   * stream, the virtual WAL stops sending its safe time, so keepalives stop moving while nothing is
   * written, and the walsender keeps streaming. Turned back on, keepalives follow the safe time
   * again.
   */
  @Test
  public void testHybridTimeKeepaliveWithSafeTimeFlagFlipped() throws Exception {
    final String slotName = "keepalive_flip_ht_slot";
    final String flag = "cdcsdk_update_restart_time_when_nothing_to_stream";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_keepalive_flip (a int PRIMARY KEY, b text)");
      // pgoutput does not support YB's default replica identity, CHANGE.
      stmt.execute("ALTER TABLE t_keepalive_flip REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub_keepalive_flip FOR TABLE t_keepalive_flip");
      stmt.execute("SELECT pg_create_logical_replication_slot("
          + "'" + slotName + "', 'pgoutput', false, false, false, 'HYBRID_TIME')");
      stmt.execute("INSERT INTO t_keepalive_flip VALUES (1, 'on')");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    try (Statement stmt = conn.createStatement()) {
      // The walsender pings every wal_sender_timeout / 2 without a reply from the client.
      stmt.execute("SET wal_sender_timeout = 2000");
    }
    PGReplicationStream stream = conn.unwrap(PGConnection.class).getReplicationAPI()
        .replicationStream()
        .logical()
        .withSlotName(slotName)
        .withStartPosition(LogSequenceNumber.valueOf(0L))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub_keepalive_flip")
        .withStatusInterval(60, TimeUnit.SECONDS)
        .start();
    try {
      // BEGIN, RELATION, INSERT, COMMIT.
      receiveMessage(stream, 4);
      long keepalive = waitForKeepalivePast(stream, publisherHybridTime());

      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, flag, "false");
      }
      checkKeepalivesHold(stream, keepalive);
      insertAndReadTransaction(stream, "t_keepalive_flip", 2, "off");

      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, flag, "true");
      }
      keepalive = waitForKeepalivePast(stream, publisherHybridTime());
      long beginLsn = insertAndReadTransaction(stream, "t_keepalive_flip", 3, "on again");
      assertTrue(String.format("BEGIN at %d is not past the keepalive at %d",
                               beginLsn, keepalive),
                 beginLsn > keepalive);
    } finally {
      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, flag, "true");
      }
      stream.close();
      conn.close();
    }
  }

  // Makes every tablet read fail with an error the virtual WAL retries: it then answers with an
  // empty response that has no safe time.
  private void setRetryableErrors(boolean on) throws Exception {
    // 2 is TestSimulateErrorCode::PeerNotLeader, and 100 no error at all: yb-ts-cli would take the
    // default, -1, for a flag of its own.
    setFlagOnAllTServers("TEST_cdc_simulate_error_for_get_changes", on ? "2" : "100");
  }

  private void setFlagOnAllTServers(String flag, String value) throws Exception {
    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tServer, flag, value);
    }
  }

  // Creates a table with one row written after its HYBRID_TIME slot was created.
  private void createKeepaliveTableAndSlot(String table, int tablets) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format(
          "CREATE TABLE %s (a int PRIMARY KEY, b text) SPLIT INTO %d TABLETS", table, tablets));
      // pgoutput does not support YB's default replica identity, CHANGE.
      stmt.execute(String.format("ALTER TABLE %s REPLICA IDENTITY DEFAULT", table));
      stmt.execute(String.format("CREATE PUBLICATION pub_%s FOR TABLE %s", table, table));
      stmt.execute(String.format("SELECT pg_create_logical_replication_slot("
          + "'slot_%s', 'pgoutput', false, false, false, 'HYBRID_TIME')", table));
      stmt.execute(String.format("INSERT INTO %s VALUES (1, 'before')", table));
    }
  }

  private static PGReplicationStream startKeepaliveStream(Connection conn, String table,
                                                          long startPosition) throws Exception {
    try (Statement stmt = conn.createStatement()) {
      // The walsender pings every wal_sender_timeout / 2 without a reply from the client.
      stmt.execute("SET wal_sender_timeout = 2000");
    }
    return conn.unwrap(PGConnection.class).getReplicationAPI()
        .replicationStream()
        .logical()
        .withSlotName("slot_" + table)
        .withStartPosition(LogSequenceNumber.valueOf(startPosition))
        .withSlotOption("proto_version", 1)
        .withSlotOption("publication_names", "pub_" + table)
        .withStatusInterval(60, TimeUnit.SECONDS)
        .start();
  }

  /**
   * While the virtual WAL can't read a tablet, for example because its leader is moving, keepalives
   * stay at the safe time reached so far instead of falling back. A transaction open
   * before that and committed meanwhile is streamed after it, past every keepalive.
   */
  @Test
  public void testHybridTimeKeepaliveDuringRetryableError() throws Exception {
    final String table = "t_keepalive_error";
    createKeepaliveTableAndSlot(table, 3);
    try (Connection txnConn = getConnectionBuilder().connect();
         Statement txnStmt = txnConn.createStatement();
         Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
      PGReplicationStream stream = startKeepaliveStream(conn, table, 0);
      // BEGIN, RELATION, INSERT, COMMIT.
      receiveMessage(stream, 4);
      txnStmt.execute("BEGIN");
      txnStmt.execute("INSERT INTO t_keepalive_error VALUES (2, 'open')");
      long keepalive = waitForKeepalivePast(stream, publisherHybridTime());

      setRetryableErrors(true);
      txnStmt.execute("COMMIT");
      keepalive = checkKeepalivesHold(stream, keepalive);

      setRetryableErrors(false);
      long beginLsn = readTransaction(stream);
      assertTrue(String.format("BEGIN at %d is not past the keepalive at %d",
                               beginLsn, keepalive),
                 beginLsn > keepalive);
      waitForKeepalivePast(stream, publisherHybridTime());
      stream.close();
    } finally {
      setRetryableErrors(false);
    }
  }

  /**
   * The same with errors from before the first poll, and again and again after it, while the
   * virtual WAL needs several GetConsistentChanges calls to poll all tablets: it answers those with
   * empty responses too.
   */
  @Test
  public void testHybridTimeKeepaliveWithRepeatedErrorsAndPartialPolls() throws Exception {
    final String table = "t_keepalive_loop";
    final String batchFlag = "cdcsdk_vwal_tablets_to_poll_batch_size";
    createKeepaliveTableAndSlot(table, 6);
    try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
      setFlagOnAllTServers(batchFlag, "1");
      setRetryableErrors(true);
      PGReplicationStream stream = startKeepaliveStream(conn, table, 0);
      long keepalive = checkKeepalivesHold(stream, lastKeepalivePosition(stream));

      setRetryableErrors(false);
      long beginLsn = readFirstTransaction(stream);
      assertTrue(String.format("BEGIN at %d is not past the keepalive at %d",
                               beginLsn, keepalive),
                 beginLsn > keepalive);

      for (int key = 2; key <= 4; key++) {
        keepalive = waitForKeepalivePast(stream, publisherHybridTime());
        setRetryableErrors(true);
        try (Statement stmt = connection.createStatement()) {
          stmt.execute(String.format("INSERT INTO %s VALUES (%d, 'during')", table, key));
        }
        keepalive = checkKeepalivesHold(stream, keepalive);
        setRetryableErrors(false);
        beginLsn = readTransaction(stream);
        assertTrue(String.format("BEGIN at %d is not past the keepalive at %d",
                                 beginLsn, keepalive),
                   beginLsn > keepalive);
      }
      stream.close();
    } finally {
      setRetryableErrors(false);
      setFlagOnAllTServers(batchFlag, "200");
    }
  }

  /**
   * A new walsender doesn't know what the last one reported, so its keepalives can start lower. A
   * client that starts from the last position it got still misses nothing and gets nothing twice,
   * also when tablets can't be read before and after the restart.
   */
  @Test
  public void testHybridTimeKeepaliveAfterRestart() throws Exception {
    final String table = "t_keepalive_restart";
    createKeepaliveTableAndSlot(table, 3);
    try {
      long keepalive;
      try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
        PGReplicationStream stream = startKeepaliveStream(conn, table, 0);
        readFirstTransaction(stream);
        keepalive = waitForKeepalivePast(stream, publisherHybridTime());
        setRetryableErrors(true);
        try (Statement stmt = connection.createStatement()) {
          stmt.execute(String.format("INSERT INTO %s VALUES (2, 'during')", table));
        }
        keepalive = checkKeepalivesHold(stream, keepalive);
        stream.close();
      }

      try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
        PGReplicationStream stream = startKeepaliveStream(conn, table, keepalive);
        checkKeepalivesHold(stream, lastKeepalivePosition(stream));
        setRetryableErrors(false);
        long beginLsn = readFirstTransaction(stream);
        assertTrue(String.format("BEGIN at %d is not past the last session's keepalive at %d",
                                 beginLsn, keepalive),
                   beginLsn > keepalive);
        assertTrue(waitForKeepalivePast(stream, publisherHybridTime()) > keepalive);
        stream.close();
      }
    } finally {
      setRetryableErrors(false);
    }
  }

  /**
   * The positions of a HYBRID_TIME slot mean what they mean in PG. A keepalive sent before a
   * transaction is complete is below its commit LSN, and one sent after it is at the end LSN of its
   * COMMIT, so confirming it confirms the transaction. While idle, sent_lsn moves with the
   * keepalives, so a client that confirms them is never ahead of it. Reads the raw messages, as the
   * driver doesn't tell a keepalive's position from that of a change.
   */
  @Test
  public void testHybridTimePositionsMatchPg() throws Exception {
    final String table = "t_positions";
    final String flag = "cdcsdk_update_restart_time_when_nothing_to_stream";
    createKeepaliveTableAndSlot(table, 1);
    try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
         Connection statConn = getConnectionBuilder().withTServer(0).connect();
         Statement statStmt = statConn.createStatement()) {
      int pid;
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("SET yb_test_walsender_keepalive_after_each_record = true");
        try (ResultSet rs = stmt.executeQuery("SELECT pg_backend_pid()")) {
          assertTrue(rs.next());
          pid = rs.getInt(1);
        }
      }
      // Without the safe time only records move the position.
      setFlagOnAllTServers(flag, "false");
      CopyDual copy = conn.unwrap(PGConnection.class).getCopyAPI().copyDual(String.format(
          "START_REPLICATION SLOT slot_%s LOGICAL 0/0 "
          + "(proto_version '1', publication_names 'pub_%s')", table, table));

      // The keepalives after BEGIN and INSERT are sent before the transaction, which goes out once
      // its COMMIT is read.
      List<Long> before = new ArrayList<>();
      StringBuilder changes = new StringBuilder();
      long commitLsn = 0;
      long endLsn = 0;
      while (endLsn == 0) {
        ByteBuffer message = readRawMessage(copy);
        char type = (char) message.get();
        long position = message.getLong();
        if (type == 'k') {
          before.add(position);
          continue;
        }
        assertEquals('w', type);
        message.getLong();  // walEnd
        message.getLong();  // sendTime
        char change = (char) message.get();
        changes.append(change);
        if (change == 'B') {
          commitLsn = message.getLong();
        } else if (change == 'C') {
          message.get();  // flags
          assertEquals(commitLsn, message.getLong());
          endLsn = message.getLong();
          assertEquals(endLsn, position);
        }
      }
      assertEquals("BRIC", changes.toString());
      assertEquals(commitLsn + 1, endLsn);
      assertTrue("keepalives before the transaction: " + before, before.size() >= 2);
      for (long position : before) {
        assertTrue(String.format("keepalive at %d before the transaction at %d is not below it",
                                 position, commitLsn),
                   position > 0 && position < commitLsn);
      }
      assertEquals(endLsn, readKeepalive(copy));
      confirmAndCheckSentLsn(copy, statStmt, pid, endLsn);
      // Nothing else moves it.
      assertEquals(endLsn, readKeepalive(copy));

      setFlagOnAllTServers(flag, "true");
      long keepalive = endLsn;
      for (int i = 0; i < 3; i++) {
        long now = publisherHybridTime();
        long deadline = System.currentTimeMillis() + 10_000L * kMultiplier;
        while (keepalive <= now) {
          assertTrue(String.format("keepalives did not pass %d: at %d", now, keepalive),
                     System.currentTimeMillis() < deadline);
          Thread.sleep(100);
          sendStatusUpdate(copy, keepalive, true /* requestReply */);
          long position = readKeepalive(copy);
          assertTrue(String.format("keepalive position went back from %d to %d",
                                   keepalive, position),
                     position >= keepalive);
          keepalive = position;
        }
        confirmAndCheckSentLsn(copy, statStmt, pid, keepalive);
        keepalive = readKeepalive(copy);
      }
      copy.endCopy();
    } finally {
      setFlagOnAllTServers(flag, "true");
    }
  }

  private static ByteBuffer readRawMessage(CopyDual copy) throws Exception {
    long deadline = System.currentTimeMillis() + 60_000L * kMultiplier;
    while (System.currentTimeMillis() < deadline) {
      byte[] message = copy.readFromCopy(false /* block */);
      if (message != null) {
        return ByteBuffer.wrap(message);
      }
      Thread.sleep(20);
    }
    throw new AssertionError("no message within the deadline");
  }

  // Reads the next message, which must be a keepalive, and returns its position.
  private static long readKeepalive(CopyDual copy) throws Exception {
    ByteBuffer message = readRawMessage(copy);
    assertEquals('k', (char) message.get());
    return message.getLong();
  }

  private static void sendStatusUpdate(CopyDual copy, long position, boolean requestReply)
      throws Exception {
    ByteBuffer update = ByteBuffer.allocate(34);
    update.put((byte) 'r');
    update.putLong(position);  // write
    update.putLong(position);  // flush
    update.putLong(position);  // apply
    update.putLong(0);         // sendTime
    update.put((byte) (requestReply ? 1 : 0));
    copy.writeToCopy(update.array(), 0, update.capacity());
    copy.flushCopy();
  }

  // Confirms the position, waits until pg_stat_replication shows it and checks that sent_lsn isn't
  // behind it. The reply it asks for is left to be read.
  private void confirmAndCheckSentLsn(CopyDual copy, Statement stmt, int pid, long position)
      throws Exception {
    sendStatusUpdate(copy, position, true /* requestReply */);
    long deadline = System.currentTimeMillis() + 10_000L * kMultiplier;
    long flushed = 0;
    while (flushed < position) {
      assertTrue(String.format("flush_lsn did not reach %d: at %d", position, flushed),
                 System.currentTimeMillis() < deadline);
      Thread.sleep(100);
      try (ResultSet rs = stmt.executeQuery(
               "SELECT sent_lsn - '0/0'::pg_lsn, coalesce(flush_lsn - '0/0'::pg_lsn, 0) "
               + "FROM pg_stat_replication WHERE pid = " + pid)) {
        assertTrue(rs.next());
        long sent = rs.getLong(1);
        flushed = rs.getLong(2);
        assertTrue(String.format("flush_lsn %d is ahead of sent_lsn %d", flushed, sent),
                   sent >= flushed);
      }
    }
  }

  private long publisherHybridTime() throws Exception {
    try (Statement stmt = connection.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT yb_get_current_hybrid_time_lsn()")) {
      assertTrue(rs.next());
      return rs.getLong(1);
    }
  }

  // getLastReceiveLSN() never goes back, so it can't show a keepalive falling back; the driver
  // keeps the last position the server sent only in a private field.
  private static long lastKeepalivePosition(PGReplicationStream stream) throws Exception {
    Field field = stream.getClass().getDeclaredField("lastServerLSN");
    field.setAccessible(true);
    return ((LogSequenceNumber) field.get(stream)).asLong();
  }

  // Waits, with nothing written, for a keepalive past the given position and returns it.
  private static long waitForKeepalivePast(PGReplicationStream stream, long position)
      throws Exception {
    long deadline = System.currentTimeMillis() + 10_000L * kMultiplier;
    while (true) {
      assertNull("nothing was written", stream.readPending());
      long keepalive = lastKeepalivePosition(stream);
      if (keepalive > position) {
        return keepalive;
      }
      assertTrue(String.format("keepalives did not pass %d: at %d", position, keepalive),
                 System.currentTimeMillis() < deadline);
      Thread.sleep(100);
    }
  }

  // Checks for a few seconds that keepalives don't go back from the given position, nor pass the
  // time of this call. Returns the last position.
  private long checkKeepalivesHold(PGReplicationStream stream, long keepalive) throws Exception {
    long now = publisherHybridTime();
    long end = System.currentTimeMillis() + 5_000L;
    while (System.currentTimeMillis() < end) {
      assertNull("nothing was sent", stream.readPending());
      long position = lastKeepalivePosition(stream);
      assertTrue(String.format("keepalive position went back from %d to %d", keepalive, position),
                 position >= keepalive);
      assertTrue(String.format("keepalive at %d passed %d", position, now), position < now);
      keepalive = position;
      Thread.sleep(100);
    }
    return keepalive;
  }

  // Inserts a row into the table and reads its BEGIN, INSERT and COMMIT; returns the BEGIN's LSN.
  private long insertAndReadTransaction(PGReplicationStream stream, String table, int key,
                                        String value) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format("INSERT INTO %s VALUES (%d, '%s')", table, key, value));
    }
    return readTransaction(stream);
  }

  // Reads a session's first transaction: BEGIN, RELATION, one row and COMMIT; returns the BEGIN's
  // LSN.
  private static long readFirstTransaction(PGReplicationStream stream) throws Exception {
    ByteBuffer begin = readReplying(stream);
    assertEquals('B', (char) begin.array()[begin.arrayOffset()]);
    long beginLsn = stream.getLastReceiveLSN().asLong();
    readReplying(stream);
    readReplying(stream);
    ByteBuffer commit = readReplying(stream);
    assertEquals('C', (char) commit.array()[commit.arrayOffset()]);
    return beginLsn;
  }

  // Reads a transaction's BEGIN, one row and COMMIT; returns the BEGIN's LSN.
  private static long readTransaction(PGReplicationStream stream) throws Exception {
    ByteBuffer begin = readReplying(stream);
    assertEquals('B', (char) begin.array()[begin.arrayOffset()]);
    long beginLsn = stream.getLastReceiveLSN().asLong();
    readReplying(stream);
    ByteBuffer commit = readReplying(stream);
    assertEquals('C', (char) commit.array()[commit.arrayOffset()]);
    return beginLsn;
  }

  // Reads the next message, replying while it waits: with the short wal_sender_timeout above,
  // a blocking read that sends nothing lets the walsender time out between batches.
  private static ByteBuffer readReplying(PGReplicationStream stream) throws Exception {
    long deadline = System.currentTimeMillis() + 60_000L * kMultiplier;
    while (System.currentTimeMillis() < deadline) {
      ByteBuffer message = stream.readPending();
      if (message != null) {
        return message;
      }
      stream.forceUpdateStatus();
      Thread.sleep(100);
    }
    throw new AssertionError("no message within the deadline");
  }

  private List<PgOutputMessage> receiveUntilCommitOfInsert(PGReplicationStream stream, String row)
      throws Exception {
    PgOutputMessage expectedInsert = PgOutputInsertMessage.Create(row);
    List<PgOutputMessage> messages = new ArrayList<>();
    while (true) {
      PgOutputMessage message = PgOutputMessageDecoder.DecodeBytes(stream.read());
      LOG.info("Row = {}", message);
      if (message == null) {
        continue;
      }
      messages.add(message);
      if (message.messageType() == PgOutputMessageType.COMMIT &&
          messages.contains(expectedInsert)) {
        return messages;
      }
    }
  }

  private String receiveUntilError(PGReplicationStream stream) throws Exception {
    try {
      while (true) {
        LOG.info("Row = {}", PgOutputMessageDecoder.DecodeBytes(stream.read()));
      }
    } catch (PSQLException e) {
      LOG.info("Expected exception", e);
      return e.getMessage();
    }
  }

  private void setTServerFlag(String flag, String value) throws Exception {
    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tServer, flag, value);
    }
  }

  @Test
  public void testAddingTableRemovedFromStreamToPublication() throws Exception {
    final String skipFlag = "cdc_skip_unqualified_tables_for_polling";
    final String slotName = "test_slot";
    Map<String, String> tserverFlags = getTServerFlags();
    tserverFlags.put("cdcsdk_tablet_not_of_interest_timeout_secs", "10");
    tserverFlags.put("update_min_cdc_indices_interval_secs", "1");
    tserverFlags.put("cdc_state_checkpoint_update_interval_ms", "0");
    restartClusterWithFlags(getMasterFlags(), tserverFlags);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (id int primary key)");
      stmt.execute("CREATE TABLE t2 (id int primary key)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t1");
    }

    Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
    createSlot(conn.unwrap(PGConnection.class).getReplicationAPI(), slotName,
        YB_OUTPUT_PLUGIN_NAME);
    PGReplicationStream stream = openStream(conn, slotName, "pub", 0);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (1)");
    }
    receiveUntilCommitOfInsert(stream, "1");

    String streamId;
    try (Statement stmt = connection.createStatement()) {
      streamId = getSingleRow(stmt, "SELECT yb_stream_id FROM pg_replication_slots").getString(0);
    }
    String t2TableId = getTableUUID("t2");
    TestUtils.waitFor(
        () -> miniCluster.getClient().getDBStreamInfo(streamId).getTableInfoList().stream()
            .noneMatch(table -> table.getTableId().toStringUtf8().equals(t2TableId)),
        60000);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("ALTER PUBLICATION pub ADD TABLE t2");
      stmt.execute("INSERT INTO t2 VALUES (101)");
      stmt.execute("INSERT INTO t1 VALUES (2)");
    }
    String error = receiveUntilError(stream);
    assertTrue(error, error.contains(skipFlag));
    conn.close();

    setTServerFlag(skipFlag, "true");
    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    stream = openStream(conn, slotName, "pub", 0);
    List<PgOutputMessage> messages = receiveUntilCommitOfInsert(stream, "2");
    assertFalse(messages.toString(), messages.contains(PgOutputInsertMessage.Create("101")));
    PgOutputCommitMessage commit = (PgOutputCommitMessage) messages.get(messages.size() - 1);
    stream.setFlushedLSN(stream.getLastReceiveLSN());
    stream.forceUpdateStatus();
    waitForRestartLSN(connection, slotName, commit.commitLSN.asLong());
    conn.close();

    setTServerFlag(skipFlag, "false");
    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    error = receiveUntilError(openStream(conn, slotName, "pub", 0));
    assertTrue(error, error.contains(skipFlag));
    conn.close();

    setTServerFlag(skipFlag, "true");
    conn = getConnectionBuilder().withTServer(0).replicationConnect();
    stream = openStream(conn, slotName, "pub", 0);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("INSERT INTO t1 VALUES (3)");
    }
    receiveUntilCommitOfInsert(stream, "3");
    stream.close();
    conn.close();
  }
}
