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


// Layer 1 of the CDC table: the write path. Every committed change of a polled table lands in
// pg_yb_cdc_changes as one row in the table's format, through leader changes and tablet splits.

#include "yb/integration-tests/cdcsdk_cdc_table_test_base.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/xcluster_consumer.h"

DECLARE_uint64(cdc_max_stream_intent_records);
DECLARE_int64(db_block_size_bytes);
DECLARE_int64(db_filter_block_size_bytes);
DECLARE_int64(db_index_block_size_bytes);
DECLARE_int64(db_write_buffer_size);
DECLARE_bool(enable_load_balancing);
DECLARE_int64(tablet_force_split_threshold_bytes);
DECLARE_uint64(tablet_split_limit_per_table);
DECLARE_int64(tablet_split_low_phase_shard_count_per_node);
DECLARE_int64(tablet_split_low_phase_size_threshold_bytes);
DECLARE_string(TEST_cdc_table_output_client_fail_commit_once_tablet);

namespace yb::cdc {

TEST_F(CDCSDKCdcTableTest, TablePublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));

  auto stream_id = ASSERT_RESULT(CreateSlot());

  // Creating the slot created the CDC table, which is not part of the stream.
  auto cdc_table = ASSERT_RESULT(
      GetTable(&test_cluster_, test_namespace_name, master::kPgYbCdcChangesTableName));
  auto stream = ASSERT_RESULT(GetCDCStream(stream_id));
  for (const auto& table_id : stream.stream().table_id()) {
    ASSERT_NE(table_id, cdc_table.table_id());
  }

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b'), (3, 'c')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'a2' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 3"));

  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(WaitForChanges(conn, 5, t1_filter));

  // id, op, value before, value after, whether the row has a transaction id. A before image
  // of an insert and an after image of a delete do not exist.
  auto rows = ASSERT_RESULT(conn.FetchAllAsString(Format(
      "SELECT $3, op, COALESCE($4, '-'), COALESCE($5, '-'), "
      "CASE WHEN transaction_id = '$0' THEN 'single' ELSE 'txn' END FROM $1 WHERE $2 "
      "ORDER BY 1, commit_time, record_time",
      kNilUuid, master::kPgYbCdcChangesTableName, t1_filter,
      Int32Value("COALESCE(after, before)", kIdAttnum), StringValue("before", kValueAttnum),
      StringValue("after", kValueAttnum))));
  ASSERT_EQ(
      rows,
      "1, I, -, a, single; 1, U, a, a2, txn; 2, I, -, b, txn; 3, I, -, c, txn; "
      "3, D, c, -, single");

  // The three changes of the transaction share its id and commit time.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(DISTINCT (transaction_id, commit_time)) FROM $0 "
          "WHERE $1 AND transaction_id != '$2'",
          master::kPgYbCdcChangesTableName, t1_filter, kNilUuid))),
      1);

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, "bucket_id != yb_hash_code(row_ybctid) % 256")), 0);

  // An image has the type and the undecoded value of each column, by attribute number. 23 and 25
  // are int4 and text.
  ASSERT_EQ(
      ASSERT_RESULT(ImagesAsText(conn, Format(
          "SELECT encode(after, 'hex') FROM $0 WHERE $1 AND op = 'I' AND $2 = '1'",
          master::kPgYbCdcChangesTableName, t1_filter, Int32Value("after", kIdAttnum)))),
      R"(columns { attnum: 1 type_oid: 23 value { int32_value: 1 } } )"
      R"(columns { attnum: 2 type_oid: 25 value { string_value: "a" } })");

  // A NULL column is present, without a value. A value that is the default of its protobuf field
  // is not left out.
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (0, NULL)"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, '')"));
  ASSERT_OK(WaitForChanges(conn, 7, t1_filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesAsText(conn, Format(
          "SELECT encode(after, 'hex') FROM $0 WHERE $1 AND $2 IN ('0', '4') ORDER BY $2",
          master::kPgYbCdcChangesTableName, t1_filter, Int32Value("after", kIdAttnum)))),
      R"(columns { attnum: 1 type_oid: 23 value { int32_value: 0 } } )"
      R"(columns { attnum: 2 type_oid: 25 }; )"
      R"(columns { attnum: 1 type_oid: 23 value { int32_value: 4 } } )"
      R"(columns { attnum: 2 type_oid: 25 value { string_value: "" } })");

  // t2 is not published.
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, ASSERT_RESULT(TableFilter("t2")))), 0);
}

TEST_F(CDCSDKCdcTableTest, AllTablesPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));

  ASSERT_RESULT(CreateSlot());

  // The CDC table must not publish its own rows.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(*) FROM pg_publication_tables WHERE tablename = '$0'",
          master::kPgYbCdcChangesTableName))),
      0);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 SELECT i, 'x' FROM generate_series(1, 10) i"));
  ASSERT_OK(WaitForChanges(conn, 20, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForChanges(conn, 10, ASSERT_RESULT(TableFilter("t2"))));

  // Nothing but those 30 changes arrives, in particular not the writes to the CDC table itself.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 30);
}

// A publication cannot name the CDC table, and one for all tables leaves it out.
TEST_F(CDCSDKCdcTableTest, PublicationOfTheCdcTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  // Creates the CDC table.
  ASSERT_RESULT(CreateSlot());

  for (const auto* statement : {
           "CREATE PUBLICATION pub2 FOR TABLE t1, public.$0",
           "ALTER PUBLICATION pub ADD TABLE public.$0",
           "ALTER PUBLICATION pub SET TABLE t1, public.$0"}) {
    SCOPED_TRACE(statement);
    ASSERT_NOK_STR_CONTAINS(
        conn.ExecuteFormat(statement, master::kPgYbCdcChangesTableName),
        Format("cannot add relation \"$0\" to publication", master::kPgYbCdcChangesTableName));
  }

  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR ALL TABLES"));
  for (const auto* publication : {"pub", "pub2"}) {
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchAllAsString(Format(
            "SELECT tablename FROM pg_publication_tables WHERE pubname = '$0'", publication))),
        "t1");
  }
}

// The tables of a colocated database share a tablet, whose poller writes the changes of the
// published tables only. The CDC table is not colocated: a colocated table cannot be hash
// partitioned.
TEST_F(CDCSDKCdcTableTest, ColocatedDatabase) {
  ASSERT_OK(SetUpCluster(1 /* num_masters */, true /* colocated */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  for (const auto& table_name : {"t1", "t2"}) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (id INT PRIMARY KEY, v TEXT)", table_name));
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY FULL", table_name));
  }
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>(Format(
      "SELECT is_colocated FROM yb_table_properties('public.$0'::regclass)",
      master::kPgYbCdcChangesTableName))));

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 SELECT i, 'x' FROM generate_series(1, 5) i"));
  ASSERT_OK(WaitForChanges(conn, 10, ASSERT_RESULT(TableFilter("t1"))));

  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, ASSERT_RESULT(TableFilter("t2")))), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 10);
}

// Without replica identity FULL, an UPDATE has no before image, and a DELETE has only the key in
// its before image. With CHANGE, the after image of an UPDATE has only the key and the columns
// that the UPDATE set.
TEST_F(CDCSDKCdcTableTest, ReplicaIdentityDefaultAndChange) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  for (const auto& [table_name, replica_identity] :
       {std::pair{"t_default", "DEFAULT"}, std::pair{"t_change", "CHANGE"}}) {
    // A third column, so that the UPDATE does not set every non-key column, which would pack it.
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (id INT PRIMARY KEY, v TEXT, w TEXT) SPLIT INTO 1 TABLETS", table_name));
    ASSERT_OK(
        conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY $1", table_name, replica_identity));
  }
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t_default, t_change"));
  ASSERT_RESULT(CreateSlot());

  for (const auto& table_name : {"t_default", "t_change"}) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'a', 'x')", table_name));
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v = 'b' WHERE id = 1", table_name));
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE id = 1", table_name));
  }

  // op, whether there is a before image, id before, then id, v and w after.
  auto changes = [&](const std::string& table_name) -> Result<std::string> {
    const auto filter = VERIFY_RESULT(TableFilter(table_name));
    RETURN_NOT_OK(WaitForChanges(conn, 3, filter));
    return conn.FetchAllAsString(Format(
        "SELECT op, CASE WHEN before IS NULL THEN 'none' ELSE 'image' END, COALESCE($2, '-'), "
        "COALESCE($3, '-'), COALESCE($4, '-'), COALESCE($5, '-') FROM $0 WHERE $1 "
        "ORDER BY commit_time, record_time",
        master::kPgYbCdcChangesTableName, filter, Int32Value("before", kIdAttnum),
        Int32Value("after", kIdAttnum), StringValue("after", kValueAttnum),
        StringValue("after", kValueAttnum + 1)));
  };
  ASSERT_EQ(
      ASSERT_RESULT(changes("t_default")),
      "I, none, -, 1, a, x; U, none, -, 1, b, x; D, image, 1, -, -, -");
  ASSERT_EQ(
      ASSERT_RESULT(changes("t_change")),
      "I, none, -, 1, a, x; U, none, -, 1, b, -; D, image, 1, -, -, -");
}

// An UPDATE of the primary key deletes the row and inserts another, in one transaction.
TEST_F(CDCSDKCdcTableTest, PrimaryKeyUpdate) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET id = 10 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 3));

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT op, $1, COALESCE($2, '-'), COALESCE($3, '-') FROM $0 "
          "ORDER BY commit_time, 2",
          master::kPgYbCdcChangesTableName, Int32Value("COALESCE(after, before)", kIdAttnum),
          StringValue("before", kValueAttnum), StringValue("after", kValueAttnum)))),
      "I, 1, -, a; D, 1, a, -; I, 10, -, a");
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(DISTINCT commit_time) FROM $0", master::kPgYbCdcChangesTableName))),
      2);
}

// A row of a table without a primary key is identified by its ybctid alone.
TEST_F(CDCSDKCdcTableTest, TableWithoutPrimaryKey) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdcsdk_stream_tables_without_primary_key) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (id INT, v TEXT) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());

  // Two rows that only differ in a column that is not a key.
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a'), (1, 'b')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE v = 'a'"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE v = 'b'"));
  ASSERT_OK(WaitForChanges(conn, 4));

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT op, COALESCE($1, '-'), COALESCE($2, '-') FROM $0 ORDER BY commit_time, 2, 3",
          master::kPgYbCdcChangesTableName, StringValue("before", kValueAttnum),
          StringValue("after", kValueAttnum)))),
      "I, -, a; I, -, b; U, a, c; D, b, -");
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(DISTINCT row_ybctid) FROM $0", master::kPgYbCdcChangesTableName))),
      2);
}

// Only public.pg_yb_cdc_changes is the CDC table. A table of that name in another schema is
// published like any other.
TEST_F(CDCSDKCdcTableTest, UserTableOfTheSameNameInAnotherSchema) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE SCHEMA s"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE s.$0 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 1 TABLETS",
      master::kPgYbCdcChangesTableName));
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE s.$0 REPLICA IDENTITY FULL", master::kPgYbCdcChangesTableName));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_RESULT(CreateSlot());

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT schemaname FROM pg_publication_tables WHERE tablename = '$0'",
          master::kPgYbCdcChangesTableName))),
      "s");

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO s.$0 SELECT i, 'a' FROM generate_series(1, 10) i",
      master::kPgYbCdcChangesTableName));
  ASSERT_OK(WaitForChanges(conn, 10));
  // The writes to the CDC table itself are not captured.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 10);
}

// Without the CDC table, a user table named like it is published, and is in the stream of a slot.
TEST_F(CDCSDKCdcTableTest, UserTableOfTheSameNameWithoutCdcTable) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_cdc_table) = false;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE public.$0 (id INT PRIMARY KEY, v TEXT)", master::kPgYbCdcChangesTableName));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT schemaname FROM pg_publication_tables WHERE tablename = '$0'",
          master::kPgYbCdcChangesTableName))),
      "public");

  auto stream_id = ASSERT_RESULT(CreateSlot());
  auto table = ASSERT_RESULT(
      GetTable(&test_cluster_, test_namespace_name, master::kPgYbCdcChangesTableName));
  auto stream = ASSERT_RESULT(GetCDCStream(stream_id));
  ASSERT_EQ(std::ranges::count(stream.stream().table_id(), table.table_id()), 1)
      << stream.stream().ShortDebugString();
}

// A table that is in the way of the CDC table fails the creation of the slot, rather than its
// pollers later.
TEST_F(CDCSDKCdcTableTest, CdcTableNameTakenByUserTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE public.$0 (id INT PRIMARY KEY, v TEXT)", master::kPgYbCdcChangesTableName));

  auto result = CreateSlot();
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().ToString(), "is not the table that replication slots write their changes to");

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE public.$0", master::kPgYbCdcChangesTableName));
  ASSERT_RESULT(CreateSlot("pub", "test_slot_2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1));
}

TEST_F(CDCSDKCdcTableTest, SysCatalogChanges) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());

  // Creating a table changes pg_class, which is one of the catalog tables of the stream.
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (id INT PRIMARY KEY)"));

  const auto relname_attnum = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT attnum::int FROM pg_attribute "
      "WHERE attrelid = 'pg_class'::regclass AND attname = 'relname'"));
  // The columns of a catalog table also come with their attribute number and type.
  ASSERT_OK(WaitForChanges(
      conn, 1,
      Format(
          "relfilenode = $0 AND $1 = 't3' AND $2 = 'name'::regtype",
          kPgClassTableOid, StringValue("after", relname_attnum),
          TypeOid("after", relname_attnum))));
}

// The rows of a transaction that rolled back to a savepoint carry the subtransactions it rolled
// back, which a reader needs to read the catalog through the transaction's intents.
TEST_F(CDCSDKCdcTableTest, AbortedSubtransactions) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd'), (5, 'e')"));
  ASSERT_OK(conn.Execute("COMMIT"));

  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(WaitForChanges(conn, 4, t1_filter));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT $2, aborted_subtxns IS NOT NULL FROM $0 WHERE $1 ORDER BY 1",
          master::kPgYbCdcChangesTableName, t1_filter, Int32Value("after", kIdAttnum)))),
      "1, 1; 3, 1; 4, 0; 5, 0");
}

// A transaction that rolled back to a savepoint spans GetChanges responses, and the write of the
// response with its COMMIT fails. The poller writes the changes of that response again, and they
// still carry the rolled back subtransactions.
TEST_F(CDCSDKCdcTableTest, AbortedSubtransactionsAfterFailedWrite) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 1);
  // A response has the changes of 10 intents at most.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_output_client_fail_commit_once_tablet) =
      tablet_ids[0];

  auto apply_failures = [this] {
    int64_t result = 0;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* consumer = static_cast<tserver::XClusterConsumer*>(
          test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer());
      if (consumer) {
        result += consumer->cdc_table_poller_metrics().apply_failures->value();
      }
    }
    return result;
  };
  const auto apply_failures_before = apply_failures();

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (0, 'x')"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 100) i"));
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(WaitForChanges(conn, 100));
  ASSERT_EQ(apply_failures() - apply_failures_before, 1);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 100);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, "aborted_subtxns IS NULL")), 0);
}

TEST_F(CDCSDKCdcTableTest, VirtualWalIsBlocked) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());

  // What the walsender does when replication is started on the slot.
  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1"));
  InitVirtualWALForCDCRequestPB req;
  req.set_stream_id(slot_id_.ToString());
  req.set_session_id(kVWALSessionId1);
  req.add_table_id(table.table_id());
  InitVirtualWALForCDCResponsePB resp;
  rpc::RpcController rpc;
  ASSERT_OK(cdc_proxy_->InitVirtualWALForCDC(req, &resp, &rpc));
  ASSERT_TRUE(resp.has_error());
  ASSERT_STR_CONTAINS(
      StatusFromPB(resp.error().status()).ToString(), "TEST_cdcsdk_enable_cdc_table");
}

// Tablets are split while rows are inserted, and then their children. The poller of a split tablet
// hands over to the pollers of its two children.
TEST_F(CDCSDKCdcTableTest, TabletSplitOfChildren) {
  TestTabletSplits(true /* split_children */);
}

// The CDC service tells a poller about the split of its tablet wherever the poller is in the
// tablet's WAL. The changes it has not read by then come from the children.
TEST_F(CDCSDKCdcTableTest, TabletSplitWithUnreadChanges) {
  TestTabletSplitWithUnreadChanges(false /* restart_master */);
}

// A child is split before the poller of its parent has handed over to it. Its own poller is told
// about the split on its first GetChanges, and passes on the position it got from the parent's.
TEST_F(CDCSDKCdcTableTest, TabletSplitOfUnpolledChild) {
  SetTabletSplitTestFlags();
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto parent = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(parent.size(), 1);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));

  // Changes in the WAL of each of the three generations, none of them read.
  PausePollerOf(parent[0]);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(21, 50) i"));
  SplitTablet("t1", parent[0], 2);
  const auto children = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(51, 80) i"));
  SplitTablet("t1", children[0], 3);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(81, 110) i"));

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 20);
  ASSERT_EQ(PolledTablets(), std::set<TabletId>{parent[0]});

  ResumePollers();
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  VerifyInserts(conn, "t1");
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 110);
}

// The leader of a tablet changes, and then the tablet is split. The poller moves to the new leader
// and starts from the tablet's row in cdc_state, so it may read changes again that the old poller
// had already written: they land on the same rows. It is the one that hands over to the children.
TEST_F(CDCSDKCdcTableTest, TabletSplitAfterLeaderChange) {
  SetTabletSplitTestFlags();
  // The test reads the tablet's leader once and expects the poller there. The load balancer would
  // move leaders while the cluster settles.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto tablets = ASSERT_RESULT(TabletLocations("t1"));
  ASSERT_EQ(tablets.size(), 1);
  const auto tablet_id = tablets[0].tablet_id();

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));

  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  ASSERT_EQ(TserversPolling(tablet_id), std::vector<size_t>{leader_index});

  PausePollerOf(tablet_id);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(21, 50) i"));
  StartYbAdminClient();
  ASSERT_OK(StepDownLeader(follower_index, tablet_id));
  ASSERT_OK(LoggedWaitFor(
      [&] { return TserversPolling(tablet_id) == std::vector<size_t>{follower_index}; }, kTimeout,
      "Wait for the poller to move to the new leader"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(51, 80) i"));
  SplitTablet("t1", tablet_id, 2);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(81, 110) i"));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 20);

  ResumePollers();
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  VerifyInserts(conn, "t1");
  // Time for a change that was written twice to show up as a second row.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 110);
}

// Tablets split on their own as the table grows, a new generation as soon as the previous one has
// been compacted. The CDC table that the pollers write to splits as well.
TEST_F(CDCSDKCdcTableTest, AutomaticTabletSplits) {
  SetTabletSplitTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  // For a tablet to have an SST file above the split threshold after a few hundred rows.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 2_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_filter_block_size_bytes) = 2_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_index_block_size_bytes) = 2_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_write_buffer_size) = 100_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_force_split_threshold_bytes) = 1_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1_KB;
  constexpr size_t kMaxTablets = 8;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_limit_per_table) = kMaxTablets;
  // Past the low phase a tablet has to reach tablet_split_high_phase_size_threshold_bytes.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = kMaxTablets;
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));

  TestThreadHolder thread_holder;
  StartInserts(&thread_holder, "t1", "repeat('x', 1000)");

  // Three generations of splits.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(TabletIds("t1")).size() >= kMaxTablets; },
      5min * kTimeMultiplier, Format("Wait for t1 to have $0 tablets", kMaxTablets)));
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  SleepFor(5s * kTimeMultiplier);

  thread_holder.Stop();
  VerifyInserts(conn, "t1");
}

// A transaction writes to a tablet, the tablet is split, and the transaction writes more and
// commits. All of it is applied in the children only.
TEST_F(CDCSDKCdcTableTest, TransactionAcrossTabletSplit) {
  SetTabletSplitTestFlags();
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 1);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));

  auto txn_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(txn_conn.Execute("BEGIN"));
  ASSERT_OK(txn_conn.Execute("INSERT INTO t1 SELECT i, 'b' FROM generate_series(101, 120) i"));
  SplitTablet("t1", tablet_ids[0], 2);
  ASSERT_OK(txn_conn.Execute("INSERT INTO t1 SELECT i, 'b' FROM generate_series(121, 140) i"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(21, 30) i"));
  ASSERT_OK(txn_conn.Execute("COMMIT"));

  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  VerifyInserts(conn, "t1");
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 70);
  // The changes of the transaction came from two tablets, and are one transaction.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(DISTINCT (transaction_id, commit_time)) FROM $0 WHERE ($1)::int > 100",
          master::kPgYbCdcChangesTableName, Int32Value("after", kIdAttnum)))),
      1);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("($0)::int > 100 AND transaction_id != '$1'",
                       Int32Value("after", kIdAttnum), kNilUuid))),
      40);
}

// Rows written before a split are updated and deleted after it. Their before images are read from
// the children.
TEST_F(CDCSDKCdcTableTest, TabletSplitWithBeforeImages) {
  SetTabletSplitTestFlags();
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 1);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  // Not read from the tablet before it is split.
  PausePollerOf(tablet_ids[0]);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id <= 5"));
  SplitTablet("t1", tablet_ids[0], 2);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id <= 10"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id > 15"));
  ResumePollers();

  // 20 inserts, 5 and 10 updates, 5 deletes.
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  ASSERT_OK(WaitForChanges(conn, 40));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 40);

  // Per kind of change: how many, with which values before and after.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(Format(
          "SELECT op, COALESCE($1, '-'), COALESCE($2, '-'), count(*) FROM $0 "
          "GROUP BY 1, 2, 3 ORDER BY 1, 2, 3",
          master::kPgYbCdcChangesTableName, StringValue("before", kValueAttnum),
          StringValue("after", kValueAttnum)))),
      "D, a, -, 5; I, -, a, 20; U, a, b, 5; U, a, c, 5; U, b, c, 5");
}

// The master restarts between the split of a tablet and the hand-over to its children. The new
// master does not know where the poller of the split tablet stopped, and has the children polled
// from their own rows in cdc_state, or from the row of the split tablet where that is ahead.
TEST_F(CDCSDKCdcTableTest, TabletSplitAcrossMasterRestart) {
  TestTabletSplitWithUnreadChanges(true /* restart_master */);
}

}  // namespace yb::cdc
