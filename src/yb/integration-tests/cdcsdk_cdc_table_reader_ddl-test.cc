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

// Layer 8 of the CDC table: the reader and catalog changes. Each change is decoded with the
// catalog as of its commit, across rewrites and DDL in transactions, and with several slots.

#include "yb/integration-tests/cdcsdk_cdc_table_reader_ddl_test_base.h"

namespace yb::cdc {

// For the tests that stream the CDC table through a walsender.
class CDCSDKCdcTableReaderDdlWalsenderTest : public CDCSDKCdcTableReaderDdlTest {};

// Tables rewritten while the walsender streams. As on the CDC service path, a rewrite streams the
// rows it copies into the new DocDB table as inserts in its own transaction, with the new schema,
// and TRUNCATE streams nothing. The changes of the table come out under its OID, whatever its
// relfilenode.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsTableRewrite) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  // A volatile default and a new column type both rewrite the table.
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN n INT DEFAULT (random() * 0)::int"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN n TYPE BIGINT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("TRUNCATE t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[integer]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[bigint]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b' n[bigint]:2\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c' n[bigint]:3\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// pgoutput across rewrites, as WalsenderStreamsTableRewrite: after each one the relation is sent
// again, with its new columns and types, under the same relation OID.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, PgoutputStreamsTableRewrite) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "t1 RELATION id:23 v:25\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(
      ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutputWithRelations)), kFirst);

  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN n INT DEFAULT (random() * 0)::int"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN n TYPE BIGINT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 2"));

  // As on the CDC service path, the rows a rewrite copies come as inserts in their own
  // transaction. PostgreSQL streams nothing for them. pgoutput also sends the relation again
  // before the next insert, with the same schema.
  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "t1 RELATION id:23 v:25 n:23\n"
      "t1 INSERT id=1 v=a n=0\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 RELATION id:23 v:25 n:20\n"
      "t1 INSERT id=1 v=a n=0\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 RELATION id:23 v:25 n:20\n"
      "t1 INSERT id=2 v=b n=2\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 UPDATE id=2 v=b n=2 -> id=2 v=c n=2\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutputWithRelations)), kAll);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, kAll, DecodePgoutputWithRelations));

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// The replica identity is a property of the relation, which a rewrite keeps: a table set to FULL
// and then rewritten streams full before images, as PostgreSQL does (#22409).
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, ReplicaIdentityKeptAcrossRewrite) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateThreeColumnTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN n INT DEFAULT (random() * 0)::int"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(GetCurrentTestTable(conn, "t1")).filter));

  ASSERT_NO_FATALS(VerifyStreamed(
      false /* pgoutput */,
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' w[text]:'x' "
      "new-tuple: id[integer]:1 v[text]:'b' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'b' w[text]:'x' n[integer]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'b' w[text]:'x' n[integer]:0 "
      "new-tuple: id[integer]:1 v[text]:'c' w[text]:'x' n[integer]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: DELETE: id[integer]:1 v[text]:'c' w[text]:'x' n[integer]:0\n"
      "COMMIT\n"));
}

// DDL that changes no pg_class row: a column renamed or dropped, a column type changed without a
// rewrite, a value added to an enum. The changes after it are decoded with the catalog as of it.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsRenamedAndDroppedColumns) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  const std::string kBefore =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' c[integer]:1\n"
      "COMMIT\n";
  const std::string kAll =
      kBefore +
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 w[text]:'b'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 w[text]:'a' "
      "new-tuple: id[integer]:1 w[text]:'c'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: DELETE: id[integer]:1 w[text]:'c'\n"
      "COMMIT\n";
  ASSERT_EQ(
      ASSERT_RESULT(StreamAcrossDdl(
          conn, {"INSERT INTO t1 VALUES (1, 'a', 1)"}, kBefore,
          {"ALTER TABLE t1 RENAME COLUMN v TO w", "ALTER TABLE t1 DROP COLUMN c",
           "INSERT INTO t1 VALUES (2, 'b')", "UPDATE t1 SET w = 'c' WHERE id = 1",
           "DELETE FROM t1 WHERE id = 1"},
          kAll)),
      kAll);
}

TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsColumnTypeChangedWithoutRewrite) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, v VARCHAR(10)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto relfilenode = [&conn]() {
    return conn.FetchRow<pgwrapper::PGOid>(
        "SELECT relfilenode FROM pg_class WHERE oid = 't1'::regclass");
  };
  const auto relfilenode_before = ASSERT_RESULT(relfilenode());

  const std::string kBefore =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[character varying]:'a'\n"
      "COMMIT\n";
  const std::string kAll =
      kBefore +
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(
      ASSERT_RESULT(StreamAcrossDdl(
          conn, {"INSERT INTO t1 VALUES (1, 'a')"}, kBefore,
          {"ALTER TABLE t1 ALTER COLUMN v TYPE TEXT", "INSERT INTO t1 VALUES (2, 'b')"}, kAll)),
      kAll);
  // A rewrite would change pg_class.
  ASSERT_EQ(ASSERT_RESULT(relfilenode()), relfilenode_before);
}

TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsEnumValueAdded) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TYPE mood AS ENUM ('sad', 'happy')"));
  ASSERT_OK(conn.Execute("CREATE TABLE en (id INT PRIMARY KEY, m mood) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE en"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  const std::string kBefore =
      "BEGIN\n"
      "table public.en: INSERT: id[integer]:1 m[public.mood]:'happy'\n"
      "COMMIT\n";
  const std::string kAll =
      kBefore +
      "BEGIN\n"
      "table public.en: INSERT: id[integer]:2 m[public.mood]:'calm'\n"
      "COMMIT\n";
  ASSERT_EQ(
      ASSERT_RESULT(StreamAcrossDdl(
          conn, {"INSERT INTO en VALUES (1, 'happy')"}, kBefore,
          {"ALTER TYPE mood ADD VALUE 'calm'", "INSERT INTO en VALUES (2, 'calm')"}, kAll)),
      kAll);
}

// pgoutput sends the relation again, with the new columns, after a DDL that changes no pg_class
// row.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, PgoutputStreamsRenamedAndDroppedColumns) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  const std::string kBefore =
      "BEGIN\n"
      "t1 INSERT id=1 v=a c=1\n"
      "COMMIT\n";
  const std::string kAll =
      kBefore +
      "BEGIN\n"
      "t1 INSERT id=2 w=b c=2\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=3 w=c\n"
      "COMMIT\n";
  ASSERT_EQ(
      ASSERT_RESULT(StreamAcrossDdl(
          conn, {"INSERT INTO t1 VALUES (1, 'a', 1)"}, kBefore,
          {"ALTER TABLE t1 RENAME COLUMN v TO w", "INSERT INTO t1 VALUES (2, 'b', 2)",
           "ALTER TABLE t1 DROP COLUMN c", "INSERT INTO t1 VALUES (3, 'c')"},
          kAll, true /* pgoutput */)),
      kAll);
}

// An ANALYZE updates pg_class, but only statistics: the walsender does not refresh its catalog,
// after which pgoutput would send the relation again. A DDL after it, or in one transaction with
// it, is still followed.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, PgoutputStreamsAcrossAnalyze) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("ANALYZE t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForChanges(conn, 1, "table_oid = 'pg_class'::regclass"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ANALYZE t1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN v TO w"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd', 4)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 4, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      true /* pgoutput */,
      "BEGIN\n"
      "t1 RELATION id:23 v:25\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=2 v=b\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 RELATION id:23 v:25 c:23\n"
      "t1 INSERT id=3 v=c c=3\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 RELATION id:23 w:25 c:23\n"
      "t1 INSERT id=4 w=d c=4\n"
      "COMMIT\n"));
}

// A walsender that stays connected for longer than the sys catalog keeps history, without a DDL in
// that time, then streams the first change of a table that is not in its caches, which the last DDL
// emptied. The sys catalog keeps history from the slot's position, which has moved on.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderOutlivesCatalogHistory) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) = 1;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical(
      "slot1", out_file, {"--status-interval=1", "--fsync-interval=1", "--no-loop"}));
  std::string expected;
  auto last_start = Now();
  for (int id = 1; id <= 4; ++id) {
    last_start = Now();
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", id));
    expected += Format(
        "BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:'a'\nCOMMIT\n", id);
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
    if (id == 1) {
      ASSERT_OK(conn.Execute("CREATE TABLE t3 (id INT PRIMARY KEY)"));
    }
  }

  auto sys_catalog = test_cluster()->mini_master()->tablet_peer();
  ASSERT_OK(LoggedWaitFor(
      [&] { return sys_catalog->get_cdc_sdk_safe_time() > last_start; },
      kTimeout, "Wait for the sys catalog's barrier to pass the DDL"));
  // Past the retention interval too, which the compaction then applies.
  SleepFor(2s);
  ASSERT_OK(CompactSystemTable());

  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  expected += "BEGIN\ntable public.t2: INSERT: id[integer]:1 v[text]:'x'\nCOMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// A walsender that reconnects after such a DDL pins the catalog as of the slot's position, from
// before the DDL, and moves it at the DDL.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderResumesBeforeColumnDdl) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto initial_flush = ASSERT_RESULT(ConfirmedFlush(conn, "slot1"));

  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out1, kAckOften));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 1)"));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' c[integer]:1\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kFirst)), kFirst);
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) != initial_flush;
      },
      kTimeout, "Wait for the slot to persist the confirmed position"));
  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());

  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN v TO w"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 DROP COLUMN c"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("t1"))));

  const auto out2 = GetTestPath("walsender2.out");
  recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out2, kAckOften));
  const std::string kSecond =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 w[text]:'b' c[integer]:2\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 w[text]:'c'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSecond)), kSecond);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table of a FOR ALL TABLES publication is dropped and a table of the same name, but with other
// columns, created, twice, while the walsender is behind all of it. Each change comes out with the
// columns of its own table.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsRecreatedTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  // With the sys catalog's poller paused, no change after it is read.
  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t2 (id INT PRIMARY KEY, w BIGINT, x TEXT) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 7, 'y')"));
  ASSERT_OK(conn.Execute("UPDATE t2 SET x = 'z' WHERE id = 1"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (k TEXT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES ('k')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, kFirst));

  ResumePollers();
  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 w[bigint]:7 x[text]:'y'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: UPDATE: old-key: id[integer]:1 w[bigint]:7 x[text]:'y' "
      "new-tuple: id[integer]:1 w[bigint]:7 x[text]:'z'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: k[text]:'k'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, kAll));

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// With transactional DDL, DDLs that change catalog tables other than pg_class and pg_attribute: a
// domain renamed (pg_type), a column default, a comment, a table constraint and an index. Each
// change comes out as PostgreSQL decodes it, with the domain's name as of the change. YugabyteDB
// has no ALTER DOMAIN ADD CONSTRAINT or ALTER TYPE ADD ATTRIBUTE.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, WalsenderStreamsAcrossOtherCatalogChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE DOMAIN posint AS INT CHECK (VALUE > 0)"));
  ASSERT_OK(conn.Execute("CREATE TYPE pair AS (a INT, b TEXT)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, d posint, p pair, v TEXT DEFAULT 'x') "
      "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 1, ROW(1, 'a'), 'a')"));
  ASSERT_OK(conn.Execute("ALTER DOMAIN posint RENAME TO pint"));
  ASSERT_OK(conn.Execute("COMMENT ON COLUMN t1.v IS 'value'"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN v SET DEFAULT 'y'"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 (id, d, p) VALUES (2, 2, ROW(2, 'b'))"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD CONSTRAINT v_not_z CHECK (v <> 'z')"));
  ASSERT_OK(conn.Execute("CREATE INDEX t1_v ON t1 (v)"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 3, ROW(3, 'c'), 'c')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET d = 4 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 4, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      false /* pgoutput */,
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 d[public.posint]:'1' p[public.pair]:'(1,a)' "
      "v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 d[public.pint]:'2' p[public.pair]:'(2,b)' "
      "v[text]:'y'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 d[public.pint]:'3' p[public.pair]:'(3,c)' "
      "v[text]:'c'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 d[public.pint]:'1' "
      "p[public.pair]:'(1,a)' v[text]:'a' new-tuple: id[integer]:1 d[public.pint]:'4' "
      "p[public.pair]:'(1,a)' v[text]:'a'\n"
      "COMMIT\n"));
}

// The poller of the sys catalog tablet lags behind a column that is added. The pollers of user
// tablets do not poll past it, and the walsender streams nothing after it. Once the poller has
// caught up, the changes after the DDL are decoded with the new column.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, WalsenderWaitsForLaggingCatalogPoller) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 5)"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET c = 1 WHERE id = 1"));
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter)), 1);
  ASSERT_EQ(ASSERT_RESULT(ReadOutput(out_file)), kFirst);

  ResumePollers();
  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b' c[integer]:5\n"
      "COMMIT\n"
      "BEGIN\n"
      // The before image is of the row as written before the column was added, which has no c.
      // PostgreSQL would print c as null.
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' "
      "new-tuple: id[integer]:1 v[text]:'a' c[integer]:1\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// With transactional DDL, the walsender decodes each change of a transaction with the catalog as of
// that change, as PostgreSQL does, also when the transaction mixes several DDLs with DML.

INSTANTIATE_TEST_CASE_P(
    Plugin, CDCSDKCdcTableDdlInTransactionTest, ::testing::Bool(),
    [](const testing::TestParamInfo<bool>& info) {
      return info.param ? "Pgoutput" : "TestDecoding";
    });

// The walsender starts long after the transaction applied, so the catalog as of each insert is
// only in the transaction's intents on the sys catalog, which are retained for the slot.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, AddColumnDmlDropColumn) {
  // So that a sys catalog barrier that is not held moves within the test's wait.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 DROP COLUMN c"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd')"));
  ASSERT_OK(WaitForChanges(conn, 4, ASSERT_RESULT(TableFilter("t1"))));
  // The sys catalog would have released the intents by now, were they not held for the slot.
  ASSERT_NO_FATALS(WaitForSysCatalogBarrierUpdate());

  // The two DDLs commit with the transaction: their own commit groups have no change.
  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "table public.t1: INSERT: id[integer]:2 v[text]:'b' c[integer]:2\n"
          "table public.t1: INSERT: id[integer]:3 v[text]:'c'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:4 v[text]:'d'\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "t1 RELATION id:23 v:25 c:23\n"
          "t1 INSERT id=2 v=b c=2\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=3 v=c\n"
          "COMMIT\n"
          "BEGIN\n"
          // PostgreSQL sends the relation again here, after the invalidations of the transaction
          // before. Its schema has not changed since the last one sent.
          "t1 INSERT id=4 v=d\n"
          "COMMIT\n")));
}

// The schema of t1 changes in transactions that end with the DDL or have only the DDL: the next
// change of t1, in a later transaction, has the new schema. PostgreSQL executes a transaction's
// invalidations at its commit, so pgoutput sends the relation again before that change. Without
// it, a subscriber would read the change with the old columns. The value of c of row 3, inserted
// before c is dropped in the same transaction, must come out as inserted.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, SchemaChangeAtEndOfTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 DROP COLUMN c"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN v TO w"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (5, 'e')"));
  ASSERT_OK(WaitForChanges(conn, 5, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:2 v[text]:'b' c[integer]:2\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:3 v[text]:'c' c[integer]:3\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:4 v[text]:'d'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:5 w[text]:'e'\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25 c:23\n"
          "t1 INSERT id=2 v=b c=2\n"
          "COMMIT\n"
          "BEGIN\n"
          // PostgreSQL does not send the relation again here: its schema is the last one sent.
          "t1 RELATION id:23 v:25 c:23\n"
          "t1 INSERT id=3 v=c c=3\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=4 v=d\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 w:25\n"
          "t1 INSERT id=5 w=e\n"
          "COMMIT\n")));
}

// A column type change that rewrites the table, between changes of the same transaction.
// PostgreSQL streams nothing for the rows that the rewrite copies. Here they come as inserts of the
// transaction, as from the CDC service, and a subscriber would fail on them with duplicate keys.
// pgoutput also sends the relation again at more points than PostgreSQL, with the same schema.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, RewriteBetweenDml) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, v TEXT, n INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 1)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN n TYPE BIGINT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'z' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(GetCurrentTestTable(conn, "t1")).filter));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[integer]:1\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:2 v[text]:'b' n[integer]:2\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[bigint]:1\n"
          "table public.t1: INSERT: id[integer]:2 v[text]:'b' n[bigint]:2\n"
          "table public.t1: INSERT: id[integer]:3 v[text]:'c' n[bigint]:3\n"
          "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' n[bigint]:1 "
          "new-tuple: id[integer]:1 v[text]:'z' n[bigint]:1\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25 n:23\n"
          "t1 INSERT id=1 v=a n=1\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25 n:23\n"
          "t1 INSERT id=2 v=b n=2\n"
          "t1 RELATION id:23 v:25 n:20\n"
          "t1 INSERT id=1 v=a n=1\n"
          "t1 INSERT id=2 v=b n=2\n"
          "t1 RELATION id:23 v:25 n:20\n"
          "t1 INSERT id=3 v=c n=3\n"
          "t1 UPDATE id=1 v=a n=1 -> id=1 v=z n=1\n"
          "COMMIT\n")));
}

// A table that exists only inside a transaction. PostgreSQL streams its insert, decoded with the
// catalog as of the insert. Here it is lost: the master polls the tables in the publication as of
// the commit, when the table no longer exists.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, CreateInsertDropTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:3 v[text]:'c'\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=2 v=b\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 INSERT id=3 v=c\n"
          "COMMIT\n")));
}

// A column and then the table are renamed between changes of a transaction, and the table stays
// in the publication. PostgreSQL sends the relation again in the next transaction, after the
// invalidations of this one; pgoutput here does not, but its schema has not changed since the
// last one sent.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, RenameColumnAndTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN v TO w"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME TO t3"));
  ASSERT_OK(conn.Execute("INSERT INTO t3 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("INSERT INTO t3 VALUES (4, 'd')"));
  ASSERT_OK(conn.Execute("UPDATE t3 SET w = 'e' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 5, ASSERT_RESULT(TableFilter("t3"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "table public.t1: INSERT: id[integer]:2 w[text]:'b'\n"
          "table public.t3: INSERT: id[integer]:3 w[text]:'c'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t3: INSERT: id[integer]:4 w[text]:'d'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t3: UPDATE: old-key: id[integer]:1 w[text]:'a' "
          "new-tuple: id[integer]:1 w[text]:'e'\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "t1 RELATION id:23 w:25\n"
          "t1 INSERT id=2 w=b\n"
          "t3 RELATION id:23 w:25\n"
          "t3 INSERT id=3 w=c\n"
          "COMMIT\n"
          "BEGIN\n"
          "t3 INSERT id=4 w=d\n"
          "COMMIT\n"
          "BEGIN\n"
          "t3 UPDATE id=1 w=a -> id=1 w=e\n"
          "COMMIT\n")));
}

// ALTER SCHEMA ... RENAME TO, which writes only pg_namespace, on its own and between changes of a
// transaction: each change has the schema's name as of the change.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, RenameSchema) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE SCHEMA s1"));
  ASSERT_OK(CreateTestTable(conn, "s1.t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE s1.t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("INSERT INTO s1.t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("ALTER SCHEMA s1 RENAME TO s2"));
  ASSERT_OK(conn.Execute("INSERT INTO s2.t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO s2.t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("ALTER SCHEMA s2 RENAME TO s3"));
  ASSERT_OK(conn.Execute("INSERT INTO s3.t1 VALUES (4, 'd')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 4, "table_oid = 's3.t1'::regclass::oid"));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table s1.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table s2.t1: INSERT: id[integer]:2 v[text]:'b'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table s2.t1: INSERT: id[integer]:3 v[text]:'c'\n"
          "table s3.t1: INSERT: id[integer]:4 v[text]:'d'\n"
          "COMMIT\n",
          "BEGIN\n"
          "s1.t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "COMMIT\n"
          "BEGIN\n"
          "s2.t1 RELATION id:23 v:25\n"
          "t1 INSERT id=2 v=b\n"
          "COMMIT\n"
          "BEGIN\n"
          // PostgreSQL does not send the relation again here: its schema is the last one sent.
          "s2.t1 RELATION id:23 v:25\n"
          "t1 INSERT id=3 v=c\n"
          "s3.t1 RELATION id:23 v:25\n"
          "t1 INSERT id=4 v=d\n"
          "COMMIT\n")));
}

// DDL on t1, DML on t2, DDL on t2, then DML on both, in one transaction.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, DdlAndDmlOnTwoTables) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 ADD COLUMN d INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 1)"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y', 2)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a' c[integer]:1\n"
          "table public.t2: INSERT: id[integer]:2 v[text]:'y' d[integer]:2\n"
          "COMMIT\n",
          "BEGIN\n"
          "t2 RELATION id:23 v:25\n"
          "t2 INSERT id=1 v=x\n"
          "t1 RELATION id:23 v:25 c:23\n"
          "t1 INSERT id=1 v=a c=1\n"
          "t2 RELATION id:23 v:25 d:23\n"
          "t2 INSERT id=2 v=y d=2\n"
          "COMMIT\n")));
}

// A replica identity change and an update in one transaction: the update comes with the replica
// identity of the transaction. (pgoutput does not stream CHANGE, so the table goes between FULL
// and DEFAULT.)
TEST_P(CDCSDKCdcTableDdlInTransactionTest, ReplicaIdentityChangeAndUpdate) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(VerifyStreamed(
      pgoutput(),
      Expected(
          "BEGIN\n"
          "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: UPDATE: id[integer]:1 v[text]:'b'\n"
          "COMMIT\n"
          "BEGIN\n"
          "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'b' "
          "new-tuple: id[integer]:1 v[text]:'c'\n"
          "COMMIT\n",
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 INSERT id=1 v=a\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 UPDATE id=1 v=b\n"
          "COMMIT\n"
          "BEGIN\n"
          "t1 RELATION id:23 v:25\n"
          "t1 UPDATE id=1 v=b -> id=1 v=c\n"
          "COMMIT\n")));
}

// A slot bound to a publication that has no table yet. The sys catalog still keeps, until the slot
// confirms it, what the walsender needs to decode a transaction that mixes DDL and DML, here one
// that adds the table to the publication.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, SysCatalogRetainedForSlotOfEmptyPublication) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub"));
  ASSERT_OK(CreatePublicationSlot("pub", "slot1"));

  auto sys_catalog = test_cluster()->mini_master()->tablet_peer();
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->get_cdc_sdk_safe_time().is_valid() &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max();
      },
      kTimeout, "Wait for the master to set the sys catalog barriers"));

  const auto ddl_start = Now();
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 2)"));
  // The walsender decodes the transaction from its intents, so the checkpoint has to stay before
  // the transaction applies. It can pass the transaction's earlier writes: the sys catalog poller
  // can poll while the transaction is open.
  const auto before_commit =
      ASSERT_RESULT(sys_catalog->GetRaftConsensus())->GetLastCommittedOpId();
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_NO_FATALS(WaitForSysCatalogBarrierUpdate());
  ASSERT_LT(sys_catalog->cdc_sdk_min_checkpoint_op_id(), before_commit);
  ASSERT_LE(sys_catalog->get_cdc_sdk_safe_time(), ddl_start);
  const auto intents = ASSERT_RESULT(
      ASSERT_RESULT(sys_catalog->shared_tablet())->transaction_participant()->TEST_CountIntents());
  ASSERT_GT(intents.num_intents, 0);

  ASSERT_NO_FATALS(VerifyStreamed(
      true /* pgoutput */,
      "BEGIN\n"
      "t1 RELATION id:23 v:25 c:23\n"
      "t1 INSERT id=1 v=a c=2\n"
      "COMMIT\n"));
}

// A table created in the transaction that writes to it, with a publication FOR ALL TABLES.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, CreateTableInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("COMMIT"));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A DDL rolled back to a savepoint is not seen by the changes after the rollback, and the insert
// made under it is not streamed.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, DdlRolledBackToSavepoint) {
  // So that a sys catalog barrier that is not held moves within the test's wait.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  // The first row of the transaction comes after the rollback, so the decoder builds the relation
  // of t1 there, while the intents of c are still the latest ones of t1's catalog rows. The ADD
  // COLUMN d overwrites them (pg_class.relnatts, attnum 3), so a relation built after it would hide
  // c without the aborted subtransaction set.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SAVEPOINT s1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (9, 'z', 9)"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN d INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(WaitForChanges(conn, 2, t1_filter));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter + " AND aborted_subtxns IS NOT NULL")), 2);
  // The master would release the intents now, were they not held for the slot.
  ASSERT_NO_FATALS(WaitForSysCatalogBarrierUpdate());

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c' d[integer]:3\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A change followed in its transaction by a rewrite, a TRUNCATE or a DROP TABLE of its table, read
// by a walsender that starts after the transaction, so that it has not seen the table's relfilenode
// before. PostgreSQL streams the change. The catalog as of the commit no longer maps the change's
// relfilenode to its table, so the reader opens the table by the OID in the CDC table row, and
// takes the replica identity of a dropped table from the catalog just before the commit. The
// expected output is inferred, not observed. Whether a TRUNCATE in a transaction block gives the
// table a new relfilenode in YugabyteDB is not known either.
class CDCSDKCdcTableChangeBeforeTableReplacedTest : public CDCSDKCdcTableTransactionalDdlTest {
 public:
  // Runs statements in one transaction on t1 and t2, publication FOR ALL TABLES, then streams
  // slot1 from a new walsender once the CDC table has the changes of wait_table. With
  // replaced_table, the walsender starts only once the tablets that the table had before the
  // transaction are deleted, as they are for a walsender that is behind.
  void StreamTransaction(
      const std::vector<std::string>& statements, const std::string& wait_table,
      int wait_changes, const std::string& expected,
      const std::optional<std::string>& replaced_table = std::nullopt) {
    if (replaced_table) {
      SetHiddenTabletDeletionTestFlags();
    }
    ASSERT_OK(SetUpCluster());
    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
    ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
    ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
    ASSERT_OK(CreateTextSlot(conn, "slot1"));
    const auto wait_filter = ASSERT_RESULT(TableFilter(wait_table));
    std::vector<TabletId> replaced_tablets;
    if (replaced_table) {
      replaced_tablets = ASSERT_RESULT(GetTestTable(*replaced_table)).tablet_ids;
    }

    ASSERT_OK(conn.Execute("BEGIN"));
    for (const auto& statement : statements) {
      ASSERT_OK(conn.Execute(statement));
    }
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_OK(WaitForChanges(conn, wait_changes, wait_filter));
    if (replaced_table) {
      ASSERT_OK(WaitForTabletsDeleted(replaced_tablets));
    }

    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
    SleepFor(3s * kTimeMultiplier);
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
    ASSERT_OK(recvlogical->Kill(SIGINT));
    ASSERT_OK(recvlogical->Wait());
  }
};

// The rewrite copies the row into the new relfilenode, which streams as an insert with the new
// schema, as WalsenderStreamsTableRewrite shows. t2's insert lets the test wait for the
// transaction.
TEST_F(CDCSDKCdcTableChangeBeforeTableReplacedTest, ChangeThenRewriteInTransaction) {
  ASSERT_NO_FATALS(StreamTransaction(
      {"INSERT INTO t1 VALUES (1, 'a')",
       "ALTER TABLE t1 ADD COLUMN n INT DEFAULT (random() * 0)::int",
       "INSERT INTO t2 VALUES (1, 'x')"},
      "t2", 1,
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[integer]:0\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"));
}

TEST_F(CDCSDKCdcTableChangeBeforeTableReplacedTest, ChangeThenTruncateInTransaction) {
  ASSERT_NO_FATALS(StreamTransaction(
      {"INSERT INTO t1 VALUES (1, 'a')", "TRUNCATE t1", "INSERT INTO t2 VALUES (1, 'x')"},
      "t2", 1,
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"));
}

TEST_F(CDCSDKCdcTableChangeBeforeTableReplacedTest, ChangeThenDropTableInTransaction) {
  ASSERT_NO_FATALS(StreamTransaction(
      {"INSERT INTO t2 VALUES (1, 'x')", "INSERT INTO t1 VALUES (1, 'a')", "DROP TABLE t2"},
      "t1", 1,
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"));
}

// The tests below are for a walsender that is behind. The master deletes a hidden table, and its
// DocDB descriptor with it, once the CDC safe time passes its hide time, whatever the slots have
// read (CdcsdkManager::GetTimeDoneWithHiddenTable). The walsender still streams the table's
// changes, since it needs neither the descriptor nor a catalog that maps the relfilenode.

// ChangeThenRewriteInTransaction with t1's first DocDB table deleted before the walsender starts.
TEST_F(CDCSDKCdcTableChangeBeforeTableReplacedTest,
       ChangeThenRewriteInTransactionReadAfterTabletsDeleted) {
  ASSERT_NO_FATALS(StreamTransaction(
      {"INSERT INTO t1 VALUES (1, 'a')",
       "ALTER TABLE t1 ADD COLUMN n INT DEFAULT (random() * 0)::int",
       "INSERT INTO t2 VALUES (1, 'x')"},
      "t2", 1,
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' n[integer]:0\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n",
      "t1"));
}

// ChangeThenDropTableInTransaction with t2 deleted before the walsender starts.
TEST_F(CDCSDKCdcTableChangeBeforeTableReplacedTest,
       ChangeThenDropTableInTransactionReadAfterTabletsDeleted) {
  ASSERT_NO_FATALS(StreamTransaction(
      {"INSERT INTO t2 VALUES (1, 'x')", "INSERT INTO t1 VALUES (1, 'a')", "DROP TABLE t2"},
      "t1", 1,
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n",
      "t2"));
}

TEST_F(CDCSDKCdcTableTransactionalDdlTest, RolledBackDropFromPublication) {
  TestRolledBackLeave(
      "CREATE PUBLICATION pub FOR TABLE t1, t2", "ALTER PUBLICATION pub DROP TABLE t2");
}

TEST_F(CDCSDKCdcTableTransactionalDdlTest, RolledBackDropTable) {
  TestRolledBackLeave("CREATE PUBLICATION pub FOR ALL TABLES", "DROP TABLE t2");
}

// pgoutput publishes the changes of a table from the ALTER PUBLICATION ADD TABLE in the same
// transaction on. t2 is also in pub2, so that the pollers write all its changes.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, PgoutputTableAddedToPublicationInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "t2 INSERT id=2 v=y\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// pgoutput publishes the changes of a table up to the ALTER PUBLICATION DROP TABLE in the same
// transaction.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, PgoutputTableDroppedFromPublicationInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "t2 INSERT id=1 v=x\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// Two slots of a database on different publications read the one CDC table that the database's
// pollers write, and each streams only its own publication. A slot that the client never confirms
// keeps its own restart point, and holds the catalog retention for the database, while the other
// slot moves on.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, TwoSlotsOnDifferentPublications) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot2"));
  const auto slot1 = ASSERT_RESULT(SlotStreamId(conn, "slot1"));
  const auto slot2 = ASSERT_RESULT(SlotStreamId(conn, "slot2"));
  const auto slot2_start = ASSERT_RESULT(SlotRestartTime(slot2));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("COMMIT"));

  // slot1 confirms what it receives every second. slot2's client confirms nothing: it reports its
  // position only every 10 minutes, and is killed before that.
  const std::vector<std::string> kAckOften{"--fsync-interval=1", "--status-interval=1"};
  const std::vector<std::string> kNoAck{"--fsync-interval=600", "--status-interval=600"};
  const auto out1 = GetTestPath("slot1.out");
  const auto out2 = GetTestPath("slot2.out");
  auto recvlogical1 = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub1", out1, kAckOften));
  auto recvlogical2 = ASSERT_RESULT(StartPgoutputRecvlogical("slot2", "pub2", out2, kNoAck));

  const std::string kSlot1 =
      "BEGIN\nt1 INSERT id=1 v=a\nCOMMIT\n"
      "BEGIN\nt1 INSERT id=2 v=b\nCOMMIT\n";
  const std::string kSlot2 =
      "BEGIN\nt2 INSERT id=1 v=x\nCOMMIT\n"
      "BEGIN\nt2 INSERT id=2 v=y\nCOMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kSlot1, DecodePgoutput)), kSlot1);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSlot2, DecodePgoutput)), kSlot2);

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(SlotRestartTime(slot1)) > slot2_start; },
      kTimeout, "Wait for slot1 to confirm its changes"));
  ASSERT_EQ(ASSERT_RESULT(SlotRestartTime(slot2)), slot2_start);

  // The slots have no state per tablet. The internal stream is polled, and the master keeps its
  // restart time, from which the catalog is retained, at that of the slowest slot.
  ASSERT_EQ(ASSERT_RESULT(CdcStateTablets(slot1)), std::set<TabletId>{kCDCSDKSlotEntryTabletId});
  ASSERT_EQ(ASSERT_RESULT(CdcStateTablets(slot2)), std::set<TabletId>{kCDCSDKSlotEntryTabletId});
  const auto poller = ASSERT_RESULT(InternalStream())->StreamId();
  ASSERT_EQ(PolledStreams(), std::set<xrepl::StreamId>{poller});
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(SlotRestartTime(poller)) == slot2_start; },
      kTimeout, "Wait for the internal stream to retain from slot2's restart time"));
  // The slots of the database, but not the internal stream.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM pg_replication_slots")), 2);

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  // Killed, so that it confirms nothing on its way out, and fails.
  ASSERT_OK(recvlogical2->Kill(SIGKILL));
  ASSERT_NOK(recvlogical2->Wait());

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (3, 'z')"));

  // slot1 resumes after what it confirmed, slot2 from its creation.
  const auto out1b = GetTestPath("slot1b.out");
  const auto out2b = GetTestPath("slot2b.out");
  recvlogical1 = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub1", out1b, kAckOften));
  recvlogical2 = ASSERT_RESULT(StartPgoutputRecvlogical("slot2", "pub2", out2b, kAckOften));
  const std::string kSlot1Resumed = "BEGIN\nt1 INSERT id=3 v=c\nCOMMIT\n";
  const std::string kSlot2Resumed = kSlot2 + "BEGIN\nt2 INSERT id=3 v=z\nCOMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1b, kSlot1Resumed, DecodePgoutput)), kSlot1Resumed);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2b, kSlot2Resumed, DecodePgoutput)), kSlot2Resumed);

  // Once slot2 confirms too, the internal stream retains from the slower of the two.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto expected =
            std::min(VERIFY_RESULT(SlotRestartTime(slot1)), VERIFY_RESULT(SlotRestartTime(slot2)));
        return expected > slot2_start && VERIFY_RESULT(SlotRestartTime(poller)) == expected;
      },
      kTimeout, "Wait for the internal stream to retain from the slower slot"));

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  ASSERT_OK(recvlogical2->Kill(SIGINT));
  ASSERT_OK(recvlogical2->Wait());
}

// The walsender decodes each change with the replica identity that its table had when the change
// was made, which its images were written with, whatever the table had when the slot was
// created. With CHANGE, a column that the update did not set is omitted, not NULL.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderReplicaIdentityChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateThreeColumnTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'e' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 6, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: id[integer]:1 v[text]:'b' w[text]:unchanged-toast-datum\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'b' w[text]:'x' "
      "new-tuple: id[integer]:1 v[text]:'c' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: id[integer]:1 v[text]:'d' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: id[integer]:1 v[text]:'e' w[text]:unchanged-toast-datum\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: DELETE: id[integer]:1 v[text]:'e' w[text]:'x'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// Two updates of one transaction with an ALTER of t1's replica identity to FULL between them. The
// producer writes the images of both with the identity as of the commit, FULL, so the walsender
// decodes both with it: the first one's old tuple is the whole row, not what the identity before
// the ALTER would give. The first statement inserts the row.
const std::vector<std::string> kUpdatesAroundReplicaIdentityFull{
    "INSERT INTO t1 VALUES (1, 'a', 'x')",
    "BEGIN",
    "UPDATE t1 SET v = 'b' WHERE id = 1",
    "ALTER TABLE t1 REPLICA IDENTITY FULL",
    "UPDATE t1 SET v = 'c' WHERE id = 1",
    "COMMIT"};

// From CHANGE, with test_decoding. With CHANGE, the first update would have no old tuple and w
// would be unchanged-toast-datum.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderReplicaIdentityChangedInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateThreeColumnTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  for (const auto& statement : kUpdatesAroundReplicaIdentityFull) {
    ASSERT_OK(conn.Execute(statement));
  }
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (100, 'end', 'end')"));
  ASSERT_OK(WaitForChanges(conn, 4, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' w[text]:'x' "
      "new-tuple: id[integer]:1 v[text]:'b' w[text]:'x'\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'b' w[text]:'x' "
      "new-tuple: id[integer]:1 v[text]:'c' w[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:100 v[text]:'end' w[text]:'end'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// From DEFAULT, with pgoutput, which cannot decode CHANGE. With DEFAULT, the first update would
// have no old tuple.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, PgoutputReplicaIdentityChangedInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateThreeColumnTable(conn, "t1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  for (const auto& statement : kUpdatesAroundReplicaIdentityFull) {
    ASSERT_OK(conn.Execute(statement));
  }
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (100, 'end', 'end')"));
  ASSERT_OK(WaitForChanges(conn, 4, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "t1 INSERT id=1 v=a w=x\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 UPDATE id=1 v=a w=x -> id=1 v=b w=x\n"
      "t1 UPDATE id=1 v=b w=x -> id=1 v=c w=x\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=100 v=end w=end\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A walsender that is far behind, with only changes of tables outside its publication to skip,
// handles its client's replies while it skips them. Otherwise a client with a receive timeout would
// drop the connection, and the next walsender would skip the same changes again.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderServesClientWhileItSkipsOtherTables) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(CreatePublicationSlot("pub1", "slot1"));
  ASSERT_OK(CreatePublicationSlot("pub2", "slot2"));

  // A query reads the changes of 1 s of commit times at most, so skipping these takes about 30.
  constexpr int kSkippedRows = 60;
  for (int i = 1; i <= kSkippedRows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t2 VALUES ($0, 'x')", i));
    SleepFor(500ms);
  }
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, kSkippedRows, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  // Each of the queries takes a second. The walsender has about 20 left once the client stops: it
  // runs a few others before it reads the changes.
  const auto out_file = GetTestPath("walsender.out");
  auto args = kAckOften;
  args.push_back("--option=proto_version=1");
  args.push_back("--option=publication_names=pub1");
  auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "slot1", out_file, args, "" /* database */,
      "-c yb_test_sleep_before_executor_start_ms=1000"));
  SleepFor(10s);

  // The client tells the walsender that it stops, and exits once the walsender has answered.
  const auto stop_start = MonoTime::Now();
  ASSERT_OK(StopRecvlogical(*recvlogical));
  const auto stop_time = MonoTime::Now() - stop_start;
  LOG(INFO) << "The client stopped in " << stop_time;
  ASSERT_LT(stop_time, 10s);
  ASSERT_STR_NOT_CONTAINS(ASSERT_RESULT(ReadOutput(out_file)), "t1");
}

// A dropped table's tablets are deleted once the CDC table has their changes, before a walsender
// reads them. The walsender still streams those changes, by the table's OID in the CDC table row.
TEST_F(CDCSDKCdcTableReaderDdlWalsenderTest, WalsenderStreamsTableDeletedBeforeRead) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 ADD COLUMN n INT DEFAULT (random() * 0)::int"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y', 2)"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForTabletsDeleted(t2.tablet_ids));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x' n[integer]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:2 v[text]:'y' n[integer]:2\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

}  // namespace yb::cdc
