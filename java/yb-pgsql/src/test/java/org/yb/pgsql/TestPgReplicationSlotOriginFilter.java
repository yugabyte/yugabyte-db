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
import com.yugabyte.replication.PGReplicationStream;
import com.yugabyte.replication.fluent.logical.ChainedLogicalStreamBuilder;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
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
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.pgsql.PgOutputMessageDecoder.*;

/** Output plugin options that leave out changes by their replication origin. */
@RunWith(value = YBTestRunner.class)
public class TestPgReplicationSlotOriginFilter extends BasePgSQLTest {
  private static final String SLOT = "test_slot";
  private static final long TIMEOUT_MS = 90_000;
  private static final String SETUP_ORIGIN =
      "SELECT pg_replication_origin_session_setup('remote')";
  private static final String RESET_ORIGIN = "SELECT pg_replication_origin_session_reset()";

  @Override
  protected int getInitialNumTServers() {
    return PgReplicationSlotTestUtil.NUM_TSERVERS;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    PgReplicationSlotTestUtil.addCommonTServerFlags(flagMap);
    toggleDDLMode(flagMap, /* useLegacy */ false);
    // pgoutput does not support the replica identity CHANGE.
    flagMap.put("ysql_yb_default_replica_identity", "DEFAULT");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    PgReplicationSlotTestUtil.addCommonMasterFlags(flagMap);
    toggleDDLMode(flagMap, /* useLegacy */ false);
    return flagMap;
  }

  @Before
  public void setUpTables() throws Exception {
    createTables();
  }

  private void createTables() throws Exception {
    waitForListenNotifyBootstrap();
    execute(
        "CREATE TABLE t1 (a int PRIMARY KEY, b text)",
        "CREATE TABLE t2 (a int PRIMARY KEY)",
        "CREATE TABLE done (a int PRIMARY KEY)",
        "CREATE PUBLICATION pub FOR ALL TABLES",
        "SELECT pg_replication_origin_create('remote')");
  }

  private void execute(String... statements) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      for (String statement : statements) {
        stmt.execute(statement);
      }
    }
  }

  private void createSlot(String name, String plugin) throws Exception {
    try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect()) {
      PgReplicationSlotTestUtil.createSlot(
          conn.unwrap(PGConnection.class).getReplicationAPI(), name, plugin);
    }
  }

  /** Reads a pgoutput slot, and describes what it sends as strings such as "INSERT t1(1, a)". */
  private class SlotReader implements AutoCloseable {
    private final Connection conn;
    private final PGReplicationStream stream;
    private final Map<Integer, String> tableNames = new HashMap<>();

    SlotReader(String slotName, String... options) throws Exception {
      conn = getConnectionBuilder().withTServer(0).replicationConnect();
      ChainedLogicalStreamBuilder builder = conn.unwrap(PGConnection.class)
          .getReplicationAPI()
          .replicationStream()
          .logical()
          .withSlotName(slotName)
          .withStartPosition(LogSequenceNumber.valueOf(0L))
          .withSlotOption("proto_version", 1)
          .withSlotOption("publication_names", "pub");
      for (int i = 0; i < options.length; i += 2) {
        builder = builder.withSlotOption(options[i], options[i + 1]);
      }
      stream = builder.start();
    }

    /**
     * Reads up to the next transaction that inserts into the table "done", which is left out of the
     * result. Acknowledges nothing.
     */
    List<String> readUntilDone() throws Exception {
      List<String> result = new ArrayList<>();
      int transactionStart = 0;
      boolean done = false;
      final long deadlineMs = System.currentTimeMillis() + TIMEOUT_MS;
      while (true) {
        ByteBuffer buffer = stream.readPending();
        if (buffer == null) {
          assertTrue("Timed out, received only: " + result,
              System.currentTimeMillis() < deadlineMs);
          Thread.sleep(10);
          continue;
        }
        PgOutputMessage message = PgOutputMessageDecoder.DecodeBytes(buffer);
        if (message instanceof PgOutputBeginMessage) {
          transactionStart = result.size();
        }
        result.add(describe(message));
        if (message instanceof PgOutputInsertMessage) {
          done = done || "done".equals(tableNames.get(((PgOutputInsertMessage) message).oid));
        } else if (message instanceof PgOutputCommitMessage && done) {
          return new ArrayList<>(result.subList(0, transactionStart));
        }
      }
    }

    void acknowledge() throws Exception {
      stream.setAppliedLSN(stream.getLastReceiveLSN());
      stream.setFlushedLSN(stream.getLastReceiveLSN());
      stream.forceUpdateStatus();
    }

    private String describe(PgOutputMessage message) {
      if (message instanceof PgOutputBeginMessage) {
        return "BEGIN";
      }
      if (message instanceof PgOutputCommitMessage) {
        return "COMMIT";
      }
      if (message instanceof PgOutputRelationMessage) {
        PgOutputRelationMessage relation = (PgOutputRelationMessage) message;
        tableNames.put(relation.oid, relation.name);
        return "RELATION " + relation.name + relation.columns.stream()
            .map(column -> column.name)
            .collect(Collectors.joining(", ", "(", ")"));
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
      return message.toString();
    }

    private String describe(PgOutputMessageTuple tuple) {
      return tuple.columns.stream()
          .map(String::valueOf)
          .collect(Collectors.joining(", ", "(", ")"));
    }

    @Override
    public void close() throws Exception {
      stream.close();
      conn.close();
    }
  }

  private void assertSlotSends(List<String> expected, String slotName, String... options)
      throws Exception {
    try (SlotReader reader = new SlotReader(slotName, options)) {
      assertEquals(expected, reader.readUntilDone());
    }
  }

  private LogSequenceNumber getConfirmedFlushLsn() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      return LogSequenceNumber.valueOf(getSingleRow(stmt, String.format(
          "SELECT confirmed_flush_lsn::text FROM pg_replication_slots WHERE slot_name = '%s'",
          SLOT)).getString(0));
    }
  }

  private void waitForConfirmedFlush(long minLsn) throws Exception {
    TestUtils.waitFor(() -> getConfirmedFlushLsn().asLong() >= minLsn, TIMEOUT_MS);
  }

  /** Local and remote inserts, updates, deletes and multi-statement transactions. */
  private void runWorkload() throws Exception {
    execute(
        "INSERT INTO t1 VALUES (1, 'local')",
        "INSERT INTO t1 VALUES (2, 'local')",
        SETUP_ORIGIN,
        "INSERT INTO t1 VALUES (3, 'remote')",
        "UPDATE t1 SET b = 'remote' WHERE a = 1",
        "DELETE FROM t1 WHERE a = 2",
        "BEGIN",
        "INSERT INTO t2 VALUES (1)",
        "INSERT INTO t1 VALUES (4, 'remote')",
        "UPDATE t1 SET b = 'remote again' WHERE a = 3",
        "DELETE FROM t1 WHERE a = 1",
        "COMMIT",
        RESET_ORIGIN,
        "UPDATE t1 SET b = 'local' WHERE a = 3",
        "DELETE FROM t1 WHERE a = 3",
        "BEGIN",
        "INSERT INTO t2 VALUES (2)",
        "INSERT INTO t1 VALUES (5, 'local')",
        "UPDATE t1 SET b = 'local' WHERE a = 4",
        "DELETE FROM t2 WHERE a = 1",
        "COMMIT",
        "INSERT INTO done VALUES (1)");
  }

  @Test
  public void testPgoutput() throws Exception {
    createSlot("slot_none", "pgoutput");
    createSlot("slot_any", "pgoutput");
    createSlot("slot_default", "pgoutput");
    runWorkload();

    assertSlotSends(
        Arrays.asList(
            "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
            "BEGIN", "INSERT t1(2, local)", "COMMIT",
            "BEGIN", "UPDATE t1(3, local)", "COMMIT",
            "BEGIN", "DELETE t1(3, NULL)", "COMMIT",
            "BEGIN",
            "RELATION t2(a)", "INSERT t2(2)",
            "INSERT t1(5, local)",
            "UPDATE t1(4, local)",
            "DELETE t2(1)",
            "COMMIT"),
        "slot_none", "origin", "none");

    List<String> everything = Arrays.asList(
        "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
        "BEGIN", "INSERT t1(2, local)", "COMMIT",
        "BEGIN", "ORIGIN: remote", "INSERT t1(3, remote)", "COMMIT",
        "BEGIN", "ORIGIN: remote", "UPDATE t1(1, remote)", "COMMIT",
        "BEGIN", "ORIGIN: remote", "DELETE t1(2, NULL)", "COMMIT",
        "BEGIN", "ORIGIN: remote",
        "RELATION t2(a)", "INSERT t2(1)",
        "INSERT t1(4, remote)",
        "UPDATE t1(3, remote again)",
        "DELETE t1(1, NULL)",
        "COMMIT",
        "BEGIN", "UPDATE t1(3, local)", "COMMIT",
        "BEGIN", "DELETE t1(3, NULL)", "COMMIT",
        "BEGIN",
        "INSERT t2(2)",
        "INSERT t1(5, local)",
        "UPDATE t1(4, local)",
        "DELETE t2(1)",
        "COMMIT");
    assertSlotSends(everything, "slot_any", "origin", "any");
    assertSlotSends(everything, "slot_default");
  }

  @Test
  public void testDecodingOnlyLocal() throws Exception {
    createSlot(SLOT, "test_decoding");
    runWorkload();

    List<String> expected = Arrays.asList(
        "BEGIN", "table public.t1: INSERT: a[integer]:1 b[text]:'local'", "COMMIT",
        "BEGIN", "table public.t1: INSERT: a[integer]:2 b[text]:'local'", "COMMIT",
        "BEGIN", "table public.t1: UPDATE: a[integer]:3 b[text]:'local'", "COMMIT",
        "BEGIN", "table public.t1: DELETE: a[integer]:3", "COMMIT",
        "BEGIN",
        "table public.t2: INSERT: a[integer]:2",
        "table public.t1: INSERT: a[integer]:5 b[text]:'local'",
        "table public.t1: UPDATE: a[integer]:4 b[text]:'local'",
        "table public.t2: DELETE: a[integer]:1",
        "COMMIT",
        "BEGIN", "table public.done: INSERT: a[integer]:1", "COMMIT");
    try (Connection conn = getConnectionBuilder().withTServer(0).replicationConnect();
         PGReplicationStream stream = conn.unwrap(PGConnection.class)
             .getReplicationAPI()
             .replicationStream()
             .logical()
             .withSlotName(SLOT)
             .withStartPosition(LogSequenceNumber.valueOf(0L))
             .withSlotOption("include-xids", false)
             .withSlotOption("only-local", true)
             .start()) {
      List<String> changes = new ArrayList<>();
      TestUtils.waitFor(() -> {
        for (ByteBuffer buffer = stream.readPending(); buffer != null;
             buffer = stream.readPending()) {
          changes.add(StandardCharsets.UTF_8.decode(buffer).toString());
        }
        return changes.size() >= expected.size();
      }, TIMEOUT_MS);
      assertEquals(expected, changes);
    }
  }

  // The schema changes of a remote session must still reach the decoding of later local rows.
  @Test
  public void testRemoteDdl() throws Exception {
    createSlot(SLOT, "pgoutput");
    execute(
        "INSERT INTO t1 VALUES (1, 'local')",
        SETUP_ORIGIN,
        "ALTER TABLE t1 ADD COLUMN c int",
        "INSERT INTO t1 VALUES (2, 'remote', 2)",
        RESET_ORIGIN,
        "INSERT INTO t1 VALUES (3, 'local', 3)",
        SETUP_ORIGIN,
        "BEGIN",
        "INSERT INTO t1 VALUES (4, 'remote', 4)",
        "ALTER TABLE t1 DROP COLUMN b",
        "INSERT INTO t1 VALUES (5, 5)",
        "COMMIT",
        RESET_ORIGIN,
        "INSERT INTO t1 VALUES (6, 6)",
        "INSERT INTO done VALUES (1)");
    assertSlotSends(
        Arrays.asList(
            "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
            "BEGIN", "RELATION t1(a, b, c)", "INSERT t1(3, local, 3)", "COMMIT",
            "BEGIN", "RELATION t1(a, c)", "INSERT t1(6, 6)", "COMMIT"),
        SLOT, "origin", "none");
  }

  // Without transactional DDL, the first row after a DDL refreshes the schema, even if that row is
  // then left out.
  @Test
  public void testRemoteDdlWithoutTransactionalDdl() throws Exception {
    Map<String, String> flags = new HashMap<>();
    toggleDDLMode(flags, /* useLegacy */ true);
    restartClusterWithFlags(flags, flags);
    createTables();

    createSlot(SLOT, "pgoutput");
    execute(
        "INSERT INTO t1 VALUES (1, 'local')",
        SETUP_ORIGIN,
        "ALTER TABLE t1 ADD COLUMN c int",
        "INSERT INTO t1 VALUES (2, 'remote', 2)",
        RESET_ORIGIN,
        "INSERT INTO t1 VALUES (3, 'local', 3)",
        "INSERT INTO done VALUES (1)");
    assertSlotSends(
        Arrays.asList(
            "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
            "BEGIN", "RELATION t1(a, b, c)", "INSERT t1(3, local, 3)", "COMMIT"),
        SLOT, "origin", "none");
  }

  // The virtual WAL merges transactions that commit at the same hybrid time into one, whose COMMIT
  // has the origin of only one of them. The local rows must be sent whichever one that is.
  @Test
  public void testCommitTimeTie() throws Exception {
    // Otherwise the safe time of a tablet can move past the forced commit time.
    Map<String, String> flags = new HashMap<>();
    flags.put("cdc_resolve_intent_lag_threshold_ms", "3600000");
    restartClusterWithFlags(flags, flags);
    createTables();

    createSlot(SLOT, "pgoutput");
    // The virtual WAL orders the transactions by the text form of their ids.
    commitLocalAndRemoteAtSameTime(1, /* remoteFirst */ true);
    commitLocalAndRemoteAtSameTime(2, /* remoteFirst */ false);
    execute("INSERT INTO done VALUES (1)");
    assertSlotSends(
        Arrays.asList(
            "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
            "BEGIN", "INSERT t1(2, local)", "COMMIT"),
        SLOT, "origin", "none");
  }

  private void commitLocalAndRemoteAtSameTime(int key, boolean remoteFirst) throws Exception {
    try (Connection localConn = getConnectionBuilder().connect();
         Connection remoteConn = getConnectionBuilder().connect();
         Statement local = localConn.createStatement();
         Statement remote = remoteConn.createStatement()) {
      remote.execute(SETUP_ORIGIN);
      String localId = beginWithInsert(local, key, "local");
      String remoteId = beginWithInsert(remote, -key, "remote");
      while (remoteId.compareTo(localId) < 0 != remoteFirst) {
        remote.execute("ROLLBACK");
        remoteId = beginWithInsert(remote, -key, "remote");
      }

      // Lets the commit time be after the writes.
      Thread.sleep(1000);
      long commitTime;
      try (Statement stmt = connection.createStatement()) {
        commitTime = getSingleRow(stmt, "SELECT yb_get_current_hybrid_time_lsn()").getLong(0);
      }
      setCommitTimeOverride(localId + "," + remoteId, commitTime);
      try {
        local.execute("COMMIT");
        remote.execute("COMMIT");
      } finally {
        setCommitTimeOverride("", 0);
      }
      remote.execute(RESET_ORIGIN);
    }
  }

  /** Returns the DocDB id of the new transaction. */
  private String beginWithInsert(Statement stmt, int key, String value) throws Exception {
    stmt.execute("BEGIN");
    stmt.execute(String.format("INSERT INTO t1 VALUES (%d, '%s')", key, value));
    return getSingleRow(stmt, "SELECT yb_get_current_transaction()::text").getString(0);
  }

  private void setCommitTimeOverride(String txnIds, long commitTime) throws Exception {
    for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tServer, "TEST_commit_time_override_txn_ids", txnIds);
      setServerFlag(tServer, "TEST_commit_time_override_ht", Long.toString(commitTime));
    }
  }

  // The client never sees a transaction that is left out, so the server must acknowledge it. Else
  // the slot would retain the changes of a mostly remote workload forever.
  @Test
  public void testFilteredTransactionIsAcknowledged() throws Exception {
    createSlot(SLOT, "pgoutput");
    try (SlotReader reader = new SlotReader(SLOT, "origin", "none")) {
      execute("INSERT INTO t1 VALUES (1, 'local')", "INSERT INTO done VALUES (1)");
      reader.readUntilDone();
      reader.acknowledge();
      waitForConfirmedFlush(reader.stream.getLastReceiveLSN().asLong());
      long confirmed = getConfirmedFlushLsn().asLong();

      execute(
          SETUP_ORIGIN,
          "BEGIN",
          "INSERT INTO t1 VALUES (2, 'remote')",
          "UPDATE t1 SET b = 'remote' WHERE a = 1",
          "COMMIT",
          RESET_ORIGIN);
      // The stream is not read meanwhile, since the driver could acknowledge a keepalive.
      waitForConfirmedFlush(confirmed + 1);
    }

    // origin = any shows that the slot is past the transaction, and not just filtering it again.
    execute("INSERT INTO t1 VALUES (3, 'local')", "INSERT INTO done VALUES (2)");
    assertSlotSends(
        Arrays.asList("BEGIN", "RELATION t1(a, b)", "INSERT t1(3, local)", "COMMIT"),
        SLOT, "origin", "any");
  }

  @Test
  public void testFilteredTransactionDoesNotAcknowledgeEarlierOne() throws Exception {
    createSlot(SLOT, "pgoutput");
    execute(
        "INSERT INTO t1 VALUES (1, 'local')",
        SETUP_ORIGIN,
        "INSERT INTO t1 VALUES (2, 'remote')",
        RESET_ORIGIN,
        "INSERT INTO t1 VALUES (3, 'local')",
        "INSERT INTO done VALUES (1)");
    List<String> expected = Arrays.asList(
        "BEGIN", "RELATION t1(a, b)", "INSERT t1(1, local)", "COMMIT",
        "BEGIN", "INSERT t1(3, local)", "COMMIT");
    assertSlotSends(expected, SLOT, "origin", "none");
    // Nothing was acknowledged, so all of it comes again.
    assertSlotSends(expected, SLOT, "origin", "none");
  }
}
