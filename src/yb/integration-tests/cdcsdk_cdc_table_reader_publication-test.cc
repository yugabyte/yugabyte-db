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

// Layer 8 of the CDC table: the reader and the catalog as of each commit. Each change is streamed
// or left out by the publication as of its commit.

#include <unistd.h>

#include "yb/integration-tests/cdcsdk_cdc_table_reader_publication_test_base.h"

#include "yb/util/scope_exit.h"

namespace yb::cdc {

using CDCSDKCdcTableWalsenderTest = CDCSDKCdcTableReaderPublicationTest;

// The last change of a test. The walsender streams in commit order, so once it is out, anything
// streamed by mistake before it is out too.
constexpr auto kSentinelInsert = "INSERT INTO t1 VALUES (100, 'end')";
const std::string kSentinel = "BEGIN\nt1 INSERT id=100 v=end\nCOMMIT\n";
const std::string kTextSentinel =
    "BEGIN\ntable public.t1: INSERT: id[integer]:100 v[text]:'end'\nCOMMIT\n";

// A table created while the walsender streams a publication FOR ALL TABLES: its changes come out,
// also those written right after the CREATE, before the master has added it to the pollers.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsNewTable) {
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

  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "table public.t2: INSERT: id[integer]:2 v[text]:'y'\n"
      "COMMIT\n" +
      kTextSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table dropped right after a write to it, while the walsender streams: that write still comes
// out, decoded with the catalog from before the DROP, and so do later changes of other tables.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsDroppedTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  // No wait between the write and the DROP: the pollers of t2 may not have written it yet.
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);
  // The drain ends, and nothing else comes out.
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// pgoutput streams the tables of the publication that the client names, and not t2.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputSkipsUnpublishedTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'a2' WHERE id = 1"));
  ASSERT_OK(conn.Execute("UPDATE t2 SET v = 'x2' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("DELETE FROM t2 WHERE id = 1"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kExpected =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 UPDATE id=1 v=a -> id=1 v=a2\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 DELETE id=1 v=a2\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table added to the publication while the walsender streams it with pgoutput: its changes come
// out from the ALTER PUBLICATION on, not those from before it, although the CDC table has them.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputStreamsTableAddedToPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  const auto t2_filter = ASSERT_RESULT(TableFilter("t2"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForChanges(conn, 1, t2_filter));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(WaitForChanges(conn, 2, t2_filter));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (3, 'z')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "t2 INSERT id=3 v=z\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=2 v=b\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table without a primary key added to the publication while the walsender of a slot that does
// not allow such tables streams it: the refresh leaves it out, although the CDC table has its
// changes, and keeps the table with a primary key added with it.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputSkipsAddedTableWithoutPrimaryKey) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE TABLE nopk (id INT, v TEXT)"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  // A slot takes the flag's value when it is created. The internal stream exists by the first slot
  // and keeps the value it had then, so the pollers still write the changes of nopk, and only the
  // walsender of slot1 can leave them out.
  ASSERT_OK(CreateTextSlot(conn, "other"));
  ASSERT_TRUE(ASSERT_RESULT(InternalStream())->IsTablesWithoutPrimaryKeyAllowed());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdcsdk_stream_tables_without_primary_key) = false;
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdcsdk_stream_tables_without_primary_key) = true;

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2, nopk"));
  ASSERT_OK(conn.Execute("INSERT INTO nopk VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'y')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("nopk"))));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "t2 INSERT id=1 v=y\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table dropped from the publication while the walsender streams it with pgoutput: its changes
// come out up to the ALTER PUBLICATION, and none after it, although the CDC table has them.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputStopsTableDroppedFromPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  const auto t2_filter = ASSERT_RESULT(TableFilter("t2"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForChanges(conn, 1, t2_filter));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n"
      "BEGIN\n"
      "t2 INSERT id=1 v=x\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (3, 'z')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "t2 INSERT id=2 v=y\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=2 v=b\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A walsender restarted across the ALTER PUBLICATION that drops t2, from a position before t2's
// last change from before the DROP. The restarted walsender pins the catalog as of its resume
// point, so that change comes out and the one after the DROP does not, and nothing that the first
// walsender had acked comes out again.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputRestartsAcrossTableDroppedFromPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  const auto initial_flush = ASSERT_RESULT(ConfirmedFlush(conn, "slot1"));

  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out1, kAckOften));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kFirst, DecodePgoutput)), kFirst);
  // The insert is the only commit group, so once the slot's position moves, it is acked.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) != initial_flush;
      },
      kTimeout, "Wait for the slot to persist the confirmed position"));
  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());

  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const auto out2 = GetTestPath("walsender2.out");
  recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out2));
  const std::string kSecond =
      "BEGIN\n"
      "t2 INSERT id=1 v=x\n"
      "COMMIT\n"
      "BEGIN\n"
      "t1 INSERT id=2 v=b\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSecond, DecodePgoutput)), kSecond);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// The publication dropped and created again while the walsender streams it with pgoutput, with no
// change in between. As upstream's pgoutput, which loads publications lazily, the walsender streams
// on: at the DROP it takes the publication as having no tables, and pgoutput would fail only on a
// change decoded while the publication is missing.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputStreamsPublicationDroppedAndCreatedAgain) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

  ASSERT_OK(conn.Execute("DROP PUBLICATION pub"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute(kSentinelInsert));

  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "t1 INSERT id=2 v=b\n"
      "COMMIT\n" +
      kSentinel;
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table that pgoutput can't stream, with replica identity CHANGE, added to the publication while
// the walsender streams: the walsender fails at the table's first change, which it does not
// stream.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderPgoutputRefusesAddedTableWithIdentityChange) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreatePgoutputSlot(conn, "slot1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = MakeRecvlogical(
      "slot1", out_file,
      {"--no-loop", "--option=proto_version=1", "--option=publication_names=pub"});
  recvlogical->PipeParentStderr();
  ASSERT_OK(recvlogical->Start());
  // Taken while the client runs: Subprocess offers its pipes only then.
  const int stderr_fd = recvlogical->ReleaseChildStderrFd();
  auto close_stderr = ScopeExit([stderr_fd] { close(stderr_fd); });
  const std::string kFirst =
      "BEGIN\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

  ASSERT_OK(conn.Execute("SET yb_default_replica_identity = 'CHANGE'"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));

  int rc = 0;
  const auto status = LoggedWaitFor(
      [&] { return recvlogical->WaitNoBlock(&rc).ok(); }, 60s * kTimeMultiplier,
      "Wait for the walsender to fail");
  if (!status.ok()) {
    WARN_NOT_OK(recvlogical->KillNoCheckIfRunning(SIGKILL), "Kill the client");
    WARN_NOT_OK(recvlogical->Wait(&rc), "Wait for the client");
  }
  ASSERT_OK(status);
  std::string error;
  char buf[4096];
  for (;;) {
    const auto n = read(stderr_fd, buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    error.append(buf, n);
  }
  ASSERT_NE(rc, 0) << error;
  ASSERT_STR_CONTAINS(error, "is not supported for output plugin pgoutput");
  ASSERT_EQ(ASSERT_RESULT(DecodePgoutput(ASSERT_RESULT(ReadOutput(out_file)))), kFirst);
}

}  // namespace yb::cdc
