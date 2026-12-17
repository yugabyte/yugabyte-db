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

// Layer 7 of the CDC table: the reader. A walsender streams every change of the CDC table
// exactly once, in commit order, across restarts, for a schema that does not change.

#include <numeric>
#include <set>

#include "yb/integration-tests/cdcsdk_cdc_table_reader_test_base.h"

DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_enable_consistent_replication_from_hash_range);

namespace yb::cdc {

using CDCSDKCdcTableWalsenderTest = CDCSDKCdcTableReaderTest;

// The walsender streams what the pollers wrote to the CDC table as the change stream of the slot,
// with the values converted the way they are from the CDC service.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  // The pollers only poll the tables of publications.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, NULL)"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'a2' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 3"));

  // The walsender starts once all of them are in the table, so that they come out in one batch.
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(WaitForChanges(conn, 6, t1_filter));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));

  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c'\n"
      "table public.t1: INSERT: id[integer]:4 v[text]:null\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' "
      "new-tuple: id[integer]:1 v[text]:'a2'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: DELETE: id[integer]:3 v[text]:'c'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  // A change made while the walsender runs follows the ones it has already streamed.
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (5, 'live')"));
  const std::string kLive =
      kExpected +
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:5 v[text]:'live'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kLive)), kLive);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A walsender restarted on the slot resumes after what the client confirmed, even when the client
// asks to start from 0/0, rather than send the slot's changes again from its creation.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderResumesFromSlot) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  // The second insert commits after this hybrid time.
  const auto before_second = ASSERT_RESULT(
      conn.FetchRow<int64_t>("SELECT yb_get_current_hybrid_time_lsn()"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(WaitForChanges(conn, 2, t1_filter));

  // Fsync and report the position every second, so that the slot confirms it soon.
  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out1, kAckOften));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kFirst)), kFirst);
  // Both transactions, not only the first, are confirmed before the client stops.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) > before_second;
      },
      kTimeout, "Wait for the slot to persist the confirmed position"));
  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(WaitForChanges(conn, 3, t1_filter));

  // pg_recvlogical starts from 0/0, so only the slot's position keeps the first two out.
  const auto out2 = GetTestPath("walsender2.out");
  recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out2, kAckOften));
  const std::string kSecond =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSecond)), kSecond);
  // Nothing else follows.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSecond)), kSecond);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A tablet that splits while the walsender streams: the pollers move from it to its children, which
// continue from where its poller stopped. Every change comes out once, also of a transaction that
// wrote before the split and commits after it, and the CDC table has no row twice.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsAcrossSplit) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_EQ(t1.tablet_ids.size(), 1);
  const auto parent_id = t1.tablet_ids[0];

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 50) i"));
  ASSERT_OK(WaitForChanges(conn, 50, t1.filter));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));

  // Its writes reach the parent, and its commit the children.
  auto open_txn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(open_txn.Execute("BEGIN"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 SELECT i, 'c' FROM generate_series(101, 150) i"));

  ASSERT_NO_FATALS(SplitTablet("t1", parent_id, 2));
  const auto children = ASSERT_RESULT(GetTestTable("t1")).tablet_ids;
  ASSERT_EQ(children.size(), 2);
  const std::set<TabletId> children_set(children.begin(), children.end());
  ASSERT_OK(LoggedWaitFor(
      [&] {
        const auto polled = PolledTablets();
        return !polled.contains(parent_id) &&
               std::ranges::all_of(
                   children, [&](const auto& child) { return polled.contains(child); });
      },
      kTimeout, "Wait for the pollers to move from the parent to the children"));

  ASSERT_OK(open_txn.Execute("COMMIT"));
  // One transaction across both children.
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'b' FROM generate_series(51, 100) i"));
  ASSERT_OK(WaitForChanges(conn, 150, t1.filter));

  // The streamed ids, each with how often it came.
  auto streamed = [&]() -> Result<std::map<int, int>> {
    std::map<int, int> ids;
    if (!Env::Default()->FileExists(out_file)) {
      return ids;
    }
    faststring data;
    RETURN_NOT_OK(ReadFileToString(Env::Default(), out_file, &data));
    std::vector<std::string> lines;
    boost::split(lines, data.ToString(), boost::is_any_of("\n"));
    const std::string kInsert = "table public.t1: INSERT: id[integer]:";
    for (const auto& line : lines) {
      if (line.starts_with(kInsert)) {
        ++ids[std::stoi(line.substr(kInsert.size()))];
      }
    }
    return ids;
  };
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(streamed()).size() == 150; }, kTimeout,
      "Wait for all 150 inserts to be streamed"));
  // Nothing comes twice, also not after the children have caught up.
  SleepFor(5s * kTimeMultiplier);
  const auto ids = ASSERT_RESULT(streamed());
  ASSERT_EQ(ids.size(), 150);
  for (const auto& [id, count] : ids) {
    ASSERT_EQ(count, 1) << "id " << id;
  }
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 150);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// Values of the types that DocDB stores differently from PostgreSQL reach the walsender as the
// QLValuePBs of an image. They must come out of the walsender as they went in. DocDB records no
// type OID for an enum, so the decoder takes its type from the relation.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsColumnTypes) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE ty (id INT PRIMARY KEY, b BIGINT, f DOUBLE PRECISION, ok BOOL, bt BYTEA, "
      "n NUMERIC, d DATE, ts TIMESTAMP, u UUID, j JSONB)"));
  ASSERT_OK(conn.Execute("ALTER TABLE ty REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE TYPE mood AS ENUM ('sad', 'happy')"));
  ASSERT_OK(conn.Execute("CREATE TABLE en (id INT PRIMARY KEY, m mood, a INT[], t TEXT[])"));
  ASSERT_OK(conn.Execute("ALTER TABLE en REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE ty, en"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO ty VALUES (1, 9223372036854775807, 1.5, true, '\\x0001ff', 123.456, "
      "'2026-11-20', '2026-11-20 10:11:12.123456', '123e4567-e89b-12d3-a456-426614174000', "
      "'{\"a\": [1, 2]}')"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO ty VALUES (2, -9223372036854775808, -0.25, false, '', -0.5, "
      "'2000-01-01', '1999-12-31 23:59:59', '00000000-0000-0000-0000-000000000000', 'null')"));
  ASSERT_OK(conn.Execute("INSERT INTO ty (id) VALUES (3)"));
  ASSERT_OK(conn.Execute("INSERT INTO en VALUES (1, 'happy', '{1,2,3}', '{a,\"b c\"}')"));
  ASSERT_OK(conn.Execute("INSERT INTO en VALUES (2, NULL, NULL, NULL)"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("ty"))));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("en"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));

  const std::string kExpected =
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:1 b[bigint]:9223372036854775807 "
      "f[double precision]:1.5 ok[boolean]:true bt[bytea]:'\\x0001ff' n[numeric]:123.456 "
      "d[date]:'2026-11-20' ts[timestamp without time zone]:'2026-11-20 10:11:12.123456' "
      "u[uuid]:'123e4567-e89b-12d3-a456-426614174000' j[jsonb]:'{\"a\": [1, 2]}'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:2 b[bigint]:-9223372036854775808 "
      "f[double precision]:-0.25 ok[boolean]:false bt[bytea]:'\\x' n[numeric]:-0.5 "
      "d[date]:'2000-01-01' ts[timestamp without time zone]:'1999-12-31 23:59:59' "
      "u[uuid]:'00000000-0000-0000-0000-000000000000' j[jsonb]:'null'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:3 b[bigint]:null f[double precision]:null "
      "ok[boolean]:null bt[bytea]:null n[numeric]:null d[date]:null "
      "ts[timestamp without time zone]:null u[uuid]:null j[jsonb]:null\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.en: INSERT: id[integer]:1 m[public.mood]:'happy' a[integer[]]:'{1,2,3}' "
      "t[text[]]:'{a,\"b c\"}'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.en: INSERT: id[integer]:2 m[public.mood]:null a[integer[]]:null "
      "t[text[]]:null\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A table without a primary key: its images carry the ybrowid that DocDB keys it by, which is no
// column of the relation and is not streamed.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsTableWithoutPrimaryKey) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (k INT, w TEXT) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a'), (2, 'b')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET w = 'c' WHERE k = 1"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE k = 2"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  // The two rows of the first insert can be on different tablets, in either order.
  const std::string kInsertA = "table public.t1: INSERT: k[integer]:1 w[text]:'a'\n";
  const std::string kInsertB = "table public.t1: INSERT: k[integer]:2 w[text]:'b'\n";
  const std::string kRest =
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: k[integer]:1 w[text]:'a' "
      "new-tuple: k[integer]:1 w[text]:'c'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: DELETE: k[integer]:2 w[text]:'b'\n"
      "COMMIT\n";
  const auto expected_length = ("BEGIN\n" + kInsertA + kInsertB + kRest).size();
  std::string output;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        output = VERIFY_RESULT(ReadOutput(out_file));
        return output.size() >= expected_length;
      },
      kTimeout, "Wait for the changes of the table without a primary key"));
  ASSERT_TRUE(
      output == "BEGIN\n" + kInsertA + kInsertB + kRest ||
      output == "BEGIN\n" + kInsertB + kInsertA + kRest)
      << output;

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// Values of types beyond those of WalsenderStreamsColumnTypes: a domain, a composite, a range, a
// stored generated column, numerics of several scales (YugabyteDB has no NaN or infinite numeric),
// intervals, timestamps with time zone and infinite ones, and a text value that PostgreSQL would
// TOAST.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsMoreColumnTypes) {
  constexpr int kLargeText = 100000;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE DOMAIN posint AS INT CHECK (VALUE > 0)"));
  ASSERT_OK(conn.Execute("CREATE TYPE pair AS (a INT, b TEXT)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE ty (id INT PRIMARY KEY, d posint, p pair, r int4range, "
      "g INT GENERATED ALWAYS AS (id * 2) STORED, n NUMERIC, i INTERVAL, tz TIMESTAMPTZ, "
      "big TEXT)"));
  ASSERT_OK(conn.Execute("ALTER TABLE ty REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE ty"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO ty VALUES (1, 5, ROW(1, 'a b'), '[1,5)', DEFAULT, 12345.6789, '1 day 02:03:04', "
      "'2026-11-20 10:11:12.123456+00', repeat('x', $0))",
      kLargeText));
  ASSERT_OK(conn.Execute(
      "INSERT INTO ty VALUES (2, NULL, NULL, 'empty', DEFAULT, -0.000100, '-1 mons', "
      "'-infinity', NULL)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO ty VALUES (3, 1, ROW(NULL, NULL), '(,3]', DEFAULT, 1e20, "
      "'1.5 seconds', 'infinity', '')"));
  ASSERT_OK(WaitForChanges(conn, 3, ASSERT_RESULT(TableFilter("ty"))));

  // As the table gives the numerics back: YugabyteDB may not keep a numeric's display scale.
  const auto numerics =
      ASSERT_RESULT(conn.FetchRows<std::string>("SELECT n::text FROM ty ORDER BY id"));
  ASSERT_EQ(numerics.size(), 3);
  // test_decoding quotes a value unless its type is one of the built-in numeric ones, which a
  // domain over one is not.
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "slot1", out_file, kTestDecodingArgs, "" /* database */, "-c timezone=UTC"));
  const auto expected = Format(
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:1 d[public.posint]:'5' p[public.pair]:'(1,\"a b\")' "
      "r[int4range]:'[1,5)' g[integer]:2 n[numeric]:$1 i[interval]:'1 day 02:03:04' "
      "tz[timestamp with time zone]:'2026-11-20 10:11:12.123456+00' big[text]:'$0'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:2 d[public.posint]:null p[public.pair]:null "
      "r[int4range]:'empty' g[integer]:4 n[numeric]:$2 i[interval]:'-1 mons' "
      "tz[timestamp with time zone]:'-infinity' big[text]:null\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.ty: INSERT: id[integer]:3 d[public.posint]:'1' p[public.pair]:'(,)' "
      "r[int4range]:'(,4)' g[integer]:6 n[numeric]:$3 i[interval]:'00:00:01.5' "
      "tz[timestamp with time zone]:'infinity' big[text]:''\n"
      "COMMIT\n",
      std::string(kLargeText, 'x'), numerics[0], numerics[1], numerics[2]);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// Values of 1 and 10 MB in text, jsonb and bytea columns, in the images of an insert and of an
// update that has the whole row before and after. Each comes out whole.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsLargeValues) {
  constexpr int kMB = 1024 * 1024;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE big (id INT PRIMARY KEY, t TEXT, j JSONB, b BYTEA, n INT) "
      "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE big REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE big"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO big VALUES (1, repeat('x', $0), jsonb_build_object('k', repeat('y', $0)), "
      "decode(repeat('ab', $0), 'hex'), 0)",
      kMB));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO big VALUES (2, repeat('z', $0), NULL, NULL, 0)", 10 * kMB));
  ASSERT_OK(conn.Execute("UPDATE big SET n = 1 WHERE id = 2"));
  const auto filter = ASSERT_RESULT(TableFilter("big"));
  ASSERT_OK(WaitForChanges(conn, 3, filter));
  ASSERT_GE(
      ASSERT_RESULT(conn.FetchRow<int32_t>(Format(
          "SELECT max(length(before))::int FROM $0 WHERE $1", master::kPgYbCdcChangesTableName,
          filter))),
      10 * kMB);

  // test_decoding leaves the NULL columns out of an old tuple, as PostgreSQL's does.
  const auto row2 = [&](int n, bool old_tuple = false) {
    return Format(
        "id[integer]:2 t[text]:'$0' $1n[integer]:$2", std::string(10 * kMB, 'z'),
        old_tuple ? "" : "j[jsonb]:null b[bytea]:null ", n);
  };
  std::string bytea_hex;
  for (int i = 0; i < kMB; ++i) {
    bytea_hex += "ab";
  }
  const auto expected = Format(
      "BEGIN\n"
      "table public.big: INSERT: id[integer]:1 t[text]:'$0' j[jsonb]:'{\"k\": \"$1\"}' "
      "b[bytea]:'\\x$2' n[integer]:0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.big: INSERT: $3\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.big: UPDATE: old-key: $5 new-tuple: $4\n"
      "COMMIT\n",
      std::string(kMB, 'x'), std::string(kMB, 'y'), bytea_hex, row2(0), row2(1),
      row2(0, true /* old_tuple */));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected));
  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// A row of 1,000 columns, inserted and updated.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsWideRow) {
  constexpr int kNumColumns = 1000;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  std::vector<std::string> columns{"id INT PRIMARY KEY"};
  std::vector<std::string> values{"1"};
  std::vector<std::string> printed{"id[integer]:1"};
  for (int i = 1; i < kNumColumns; ++i) {
    columns.push_back(Format("c$0 INT", i));
    values.push_back(AsString(i));
    printed.push_back(Format("c$0[integer]:$0", i));
  }
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE wide ($0) SPLIT INTO 1 TABLETS", JoinStrings(columns, ", ")));
  ASSERT_OK(conn.Execute("ALTER TABLE wide REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE wide"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO wide VALUES ($0)", JoinStrings(values, ", ")));
  ASSERT_OK(conn.Execute("UPDATE wide SET c500 = -1 WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("wide"))));

  const auto before = JoinStrings(printed, " ");
  printed[500] = "c500[integer]:-1";
  const auto after = JoinStrings(printed, " ");
  const auto expected = Format(
      "BEGIN\n"
      "table public.wide: INSERT: $0\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.wide: UPDATE: old-key: $0 new-tuple: $1\n"
      "COMMIT\n",
      before, after);
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected));
  ASSERT_OK(StopRecvlogical(*recvlogical));
}

namespace {

// The ids that each transaction of a test_decoding output inserted into the table, in the order
// of the transactions.
std::vector<std::set<int>> InsertedIdsByTransaction(
    const std::string& output, const std::string& table_name) {
  std::vector<std::string> lines;
  boost::split(lines, output, boost::is_any_of("\n"));
  const auto insert = Format("table public.$0: INSERT: id[integer]:", table_name);
  std::vector<std::set<int>> transactions;
  for (const auto& line : lines) {
    if (line == "BEGIN") {
      transactions.emplace_back();
    } else if (line.starts_with(insert) && !transactions.empty()) {
      transactions.back().insert(std::stoi(line.substr(insert.size())));
    }
  }
  return transactions;
}

std::set<int> IdRange(int first, int last) {
  std::set<int> ids;
  for (int id = first; id <= last; ++id) {
    ids.insert(id);
  }
  return ids;
}

}  // namespace

// The client is killed after it has received a transaction and before it confirms it. The next
// client gets that transaction again, whole, and nothing that the slot had confirmed.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderResendsUnconfirmedTransactionAfterClientCrash) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(WaitForChanges(conn, 2, t1_filter));
  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out1, kAckOften));
  ASSERT_OK(WaitForTransactions(out1, 2));
  const auto commit_time_2 = ASSERT_RESULT(CommitTimeOfInsert(conn, t1_filter, 2));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) >= commit_time_2;
      },
      kTimeout, "Wait for the slot to confirm the first two transactions"));
  ASSERT_OK(StopRecvlogical(*recvlogical));
  const auto confirmed = ASSERT_RESULT(ConfirmedFlush(conn, "slot1"));

  ASSERT_OK(InsertRows(conn, "t1", 3, 42));
  ASSERT_OK(WaitForChanges(conn, 42, t1_filter));
  // A client that confirms nothing for an hour.
  const auto out2 = GetTestPath("walsender2.out");
  recvlogical = ASSERT_RESULT(StartRecvlogical(
      "slot1", out2, {"--fsync-interval=3600", "--status-interval=3600"}));
  const auto output2 = ASSERT_RESULT(WaitForTransactions(out2, 1));
  ASSERT_EQ(InsertedIdsByTransaction(output2, "t1"), std::vector<std::set<int>>{IdRange(3, 42)});
  ASSERT_OK(recvlogical->Kill(SIGKILL));
  ASSERT_NOK(recvlogical->Wait());
  ASSERT_OK(WaitForSlotInactive("slot1"));
  ASSERT_EQ(ASSERT_RESULT(ConfirmedFlush(conn, "slot1")), confirmed);

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (43, 'c')"));
  const auto out3 = GetTestPath("walsender3.out");
  recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out3, kAckOften));
  const auto output3 = ASSERT_RESULT(WaitForTransactions(out3, 2));
  ASSERT_EQ(
      InsertedIdsByTransaction(output3, "t1"), (std::vector<std::set<int>>{IdRange(3, 42), {43}}));
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out3, output3));

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// With a batch of a few rows, a full batch ends inside a transaction, which comes out whole with
// the next batch, and a transaction larger than a batch is read whole. Every transaction comes out
// once, whole, and in commit order.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsWholeTransactionsAcrossBatches) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  // Each statement is one transaction. The 12-row one is larger than a batch of 5.
  const std::vector<std::pair<int, int>> kTransactions{
      {1, 3}, {4, 6}, {7, 18}, {19, 20}, {21, 23}, {24, 24}};
  for (const auto& [first, last] : kTransactions) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO t1 SELECT i, 'a' FROM generate_series($0, $1) i", first, last));
  }
  ASSERT_OK(WaitForChanges(conn, 24, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "slot1", out_file, kTestDecodingArgs, "" /* database */,
      "-c yb_test_cdc_table_reader_batch_rows=5"));

  std::vector<std::set<int>> expected;
  for (const auto& [first, last] : kTransactions) {
    expected.push_back(IdRange(first, last));
  }
  std::vector<std::set<int>> streamed;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        streamed = InsertedIdsByTransaction(VERIFY_RESULT(ReadOutput(out_file)), "t1");
        return streamed.size() >= expected.size();
      },
      kTimeout, "Wait for every transaction to be streamed"));
  // Nothing else follows.
  SleepFor(3s * kTimeMultiplier);
  streamed = InsertedIdsByTransaction(ASSERT_RESULT(ReadOutput(out_file)), "t1");
  ASSERT_EQ(streamed, expected);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A transaction of only DML with savepoints, nested, released and rolled back to: what was rolled
// back is not streamed. The same for a transaction that is open across a split of its tablet.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsTransactionsWithSavepoints) {
  SetTabletSplitTestFlags();
  auto conn = ASSERT_RESULT(SetUpStreamedTable(1 /* num_tablets */));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("SAVEPOINT s1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("SAVEPOINT s2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd')"));
  ASSERT_OK(conn.Execute("RELEASE SAVEPOINT s1"));
  ASSERT_OK(conn.Execute("SAVEPOINT s3"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'x' WHERE id = 1"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 2"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s3"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'e' WHERE id = 4"));
  ASSERT_OK(conn.Execute("COMMIT"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "table public.t1: INSERT: id[integer]:4 v[text]:'d'\n"
      "table public.t1: UPDATE: old-key: id[integer]:4 v[text]:'d' "
      "new-tuple: id[integer]:4 v[text]:'e'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  // Rows for the split to divide.
  ASSERT_OK(InsertRows(conn, "t1", 100, 149));
  auto open_txn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(open_txn.Execute("BEGIN"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 VALUES (5, 'f')"));
  ASSERT_OK(open_txn.Execute("SAVEPOINT s1"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 VALUES (6, 'g')"));
  ASSERT_OK(open_txn.Execute("ROLLBACK TO SAVEPOINT s1"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 VALUES (7, 'h')"));
  ASSERT_NO_FATALS(SplitTablet("t1", ASSERT_RESULT(TabletIds("t1"))[0], 2));
  ASSERT_OK(open_txn.Execute("SAVEPOINT s2"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 VALUES (8, 'i')"));
  ASSERT_OK(open_txn.Execute("ROLLBACK TO SAVEPOINT s2"));
  ASSERT_OK(open_txn.Execute("INSERT INTO t1 VALUES (9, 'j')"));
  ASSERT_OK(open_txn.Execute("COMMIT"));

  const auto output = ASSERT_RESULT(WaitForTransactions(out_file, 3));
  ASSERT_EQ(
      InsertedIdsByTransaction(output, "t1"),
      (std::vector<std::set<int>>{{1, 2, 4}, IdRange(100, 149), {5, 7, 9}}));
  ASSERT_TRUE(output.starts_with(kFirst)) << output;
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, output));

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// Two slots of one database each stream every change, and the position of one does not move with
// the acks of the other.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsTwoSlots) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(CreateTextSlot(conn, "slot2"));
  const auto slot2_initial_flush = ASSERT_RESULT(ConfirmedFlush(conn, "slot2"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const auto before_second = ASSERT_RESULT(
      conn.FetchRow<int64_t>("SELECT yb_get_current_hybrid_time_lsn()"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(WaitForChanges(conn, 2, ASSERT_RESULT(TableFilter("t1"))));

  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical1 = ASSERT_RESULT(StartRecvlogical("slot1", out1, kAckOften));
  const auto out2 = GetTestPath("walsender2.out");
  auto recvlogical2 = ASSERT_RESULT(
      StartRecvlogical("slot2", out2, {"--status-interval=0", "--fsync-interval=0"}));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kExpected)), kExpected);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kExpected)), kExpected);

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) > before_second;
      },
      kTimeout, "Wait for slot1 to persist the confirmed position"));
  ASSERT_EQ(ASSERT_RESULT(ConfirmedFlush(conn, "slot2")), slot2_initial_flush);

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  ASSERT_OK(recvlogical2->Kill(SIGINT));
  ASSERT_OK(recvlogical2->Wait());
}

// pg_stat_replication lists a walsender that streams from the CDC table, with another slot that was
// never streamed. The entries of both slots and of the internal stream have no active_pid.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderIsInPgStatReplication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(CreateTextSlot(conn, "never_streamed"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));

  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM pg_stat_replication")), 1);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// A slot in each of two databases: each database has its own pollers and CDC table, and each slot
// streams the changes of its database.
TEST_F(CDCSDKCdcTableWalsenderTest, SlotInSecondDatabase) {
  ASSERT_OK(SetUpCluster());
  const std::string kSecondDatabase = "db2";
  auto conn1 = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0", kSecondDatabase));
  auto conn2 = ASSERT_RESULT(test_cluster_.ConnectToDB(kSecondDatabase));
  for (auto* conn : {&conn1, &conn2}) {
    ASSERT_OK(CreateTestTable(*conn, "t1"));
    ASSERT_OK(conn->Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  }
  ASSERT_OK(CreateTextSlot(conn1, "slot1"));
  ASSERT_OK(CreateTextSlot(conn2, "slot2"));

  ASSERT_OK(conn1.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn2.Execute("INSERT INTO t1 VALUES (1, 'x')"));
  ASSERT_OK(conn2.Execute("UPDATE t1 SET v = 'y' WHERE id = 1"));

  const auto out1 = GetTestPath("slot1.out");
  const auto out2 = GetTestPath("slot2.out");
  auto recvlogical1 = ASSERT_RESULT(StartRecvlogical("slot1", out1));
  auto recvlogical2 = ASSERT_RESULT(StartRecvlogical("slot2", out2, {}, kSecondDatabase));
  const std::string kSlot1 =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  const std::string kSlot2 =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'x' "
      "new-tuple: id[integer]:1 v[text]:'y'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kSlot1)), kSlot1);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSlot2)), kSlot2);

  // A change in either database while both stream.
  ASSERT_OK(conn2.Execute("INSERT INTO t1 VALUES (2, 'live')"));
  ASSERT_OK(conn1.Execute("INSERT INTO t1 VALUES (2, 'live')"));
  const std::string kLive =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'live'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kSlot1 + kLive)), kSlot1 + kLive);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, kSlot2 + kLive)), kSlot2 + kLive);

  // The internal stream of each database is polled, and no slot's.
  ASSERT_EQ(
      PolledStreams(),
      (std::set<xrepl::StreamId>{
          ASSERT_RESULT(InternalStream())->StreamId(),
          ASSERT_RESULT(InternalStream(kSecondDatabase))->StreamId()}));

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  ASSERT_OK(recvlogical2->Kill(SIGINT));
  ASSERT_OK(recvlogical2->Wait());
}

// Slots dropped and created while another slot streams under a steady write load: the streaming
// slot misses nothing, a new slot streams everything from its creation on, and the pollers stop
// once the last slot of the database is dropped.
TEST_F(CDCSDKCdcTableWalsenderTest, SlotDroppedWhileAnotherStreams) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(CreateTextSlot(conn, "slot2"));

  constexpr int kFirstRows = 10;
  for (int id = 1; id <= kFirstRows; ++id) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", id));
  }

  const std::vector<std::string> kAckOften{"--fsync-interval=1", "--status-interval=1"};
  const auto out1 = GetTestPath("slot1.out");
  const auto out2 = GetTestPath("slot2.out");
  auto recvlogical1 = ASSERT_RESULT(StartRecvlogical("slot1", out1, kAckOften));
  auto recvlogical2 = ASSERT_RESULT(StartRecvlogical("slot2", out2, kAckOften));
  std::string first;
  for (int id = 1; id <= kFirstRows; ++id) {
    first += Format("BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:'a'\nCOMMIT\n", id);
  }
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, first)), first);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, first)), first);

  // One row at a time, so that slot3 starts in the middle of them.
  constexpr int kLastId = 300;
  TestThreadHolder writer;
  writer.AddThreadFunctor([this, &stop = writer.stop_flag()] {
    auto writer_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    for (int id = kFirstRows + 1; id <= kLastId && !stop.load(); ++id) {
      ASSERT_OK(writer_conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'b')", id));
      SleepFor(20ms);
    }
  });

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  ASSERT_OK(DropInactiveSlot(conn, "slot1"));
  ASSERT_OK(CreateTextSlot(conn, "slot3"));
  const auto out3 = GetTestPath("slot3.out");
  auto recvlogical3 = ASSERT_RESULT(StartRecvlogical("slot3", out3, kAckOften));
  writer.JoinAll();

  // Every row in order on slot2, and on slot3 every row from some row on.
  std::vector<int> all_ids(kLastId);
  std::iota(all_ids.begin(), all_ids.end(), 1);
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        faststring data;
        RETURN_NOT_OK(ReadFileToString(Env::Default(), out2, &data));
        return InsertedIds(data.ToString(), "t1").size() >= all_ids.size();
      },
      kTimeout, "Wait for slot2 to stream every row"));
  faststring data2;
  ASSERT_OK(ReadFileToString(Env::Default(), out2, &data2));
  ASSERT_EQ(InsertedIds(data2.ToString(), "t1"), all_ids);
  std::vector<int> slot3_ids;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        if (!Env::Default()->FileExists(out3)) {
          return false;
        }
        faststring data;
        RETURN_NOT_OK(ReadFileToString(Env::Default(), out3, &data));
        slot3_ids = InsertedIds(data.ToString(), "t1");
        return !slot3_ids.empty() && slot3_ids.back() == kLastId;
      },
      kTimeout, "Wait for slot3 to stream the last row"));
  LOG(INFO) << "slot3 streams from row " << slot3_ids.front();
  ASSERT_GT(slot3_ids.front(), kFirstRows);
  ASSERT_EQ(
      slot3_ids, std::vector<int>(all_ids.begin() + slot3_ids.front() - 1, all_ids.end()));

  // With the last slot of the database dropped, nothing is polled.
  ASSERT_NE(NumPollers(), 0);
  for (auto* recvlogical : {&recvlogical2, &recvlogical3}) {
    ASSERT_OK((*recvlogical)->Kill(SIGINT));
    ASSERT_OK((*recvlogical)->Wait());
  }
  ASSERT_OK(DropInactiveSlot(conn, "slot2"));
  ASSERT_OK(DropInactiveSlot(conn, "slot3"));
  ASSERT_OK(LoggedWaitFor(
      [&] { return NumPollers() == 0; }, kTimeout,
      "Wait for the pollers to stop with the last slot"));
}

// The replica identity is a property of the table: every slot streams a change with the one the
// table had when the change was made, whatever it was when the slot was created.
TEST_F(CDCSDKCdcTableWalsenderTest, ReplicaIdentityIsTheTables) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(CreateTextSlot(conn, "slot2"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));

  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' "
      "new-tuple: id[integer]:1 v[text]:'b'\n"
      "COMMIT\n";
  for (const auto& slot_name : {"slot1", "slot2"}) {
    const auto out_file = GetTestPath(Format("$0.out", slot_name));
    auto recvlogical = ASSERT_RESULT(StartRecvlogical(slot_name, out_file));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected) << slot_name;
    ASSERT_OK(recvlogical->Kill(SIGINT));
    ASSERT_OK(recvlogical->Wait());
  }
}

// A table created after the slot was, which the slot has no replica identity for, streams through
// test_decoding and through pgoutput, whose start checks the replica identities of the
// publication's tables.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderStreamsTableCreatedAfterSlot) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('slot2', 'pgoutput', false, false, "
      "false, 'HYBRID_TIME')"));

  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(WaitForPolling(ASSERT_RESULT(GetTestTable("t2")), true /* polled */));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'after_slot')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t2"))));

  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical1 = ASSERT_RESULT(StartRecvlogical("slot1", out1));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'after_slot'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, kExpected)), kExpected);

  // pgoutput writes binary messages: the relation message has the table's name, and the insert
  // has the value as text.
  const auto out2 = GetTestPath("walsender2.out");
  auto recvlogical2 = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "slot2", out2, {"--option=proto_version=1", "--option=publication_names=pub"}));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto output = VERIFY_RESULT(ReadOutput(out2));
        return output.find("t2") != std::string::npos &&
               output.find("after_slot") != std::string::npos;
      },
      kTimeout, "Wait for pgoutput to stream the insert into t2"));
  ASSERT_TRUE(recvlogical2->IsRunning());

  ASSERT_OK(recvlogical1->Kill(SIGINT));
  ASSERT_OK(recvlogical1->Wait());
  ASSERT_OK(recvlogical2->Kill(SIGINT));
  ASSERT_OK(recvlogical2->Wait());
}

// LISTEN/NOTIFY reads its slot through the virtual WAL, which the CDC service still serves for it
// while the CDC table is on. LISTEN fails if its poller cannot start.
TEST_F(CDCSDKCdcTableWalsenderTest, ListenNotifyWithCdcTable) {
  ASSERT_OK(SetUpCluster());
  auto listener = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(listener.Execute("LISTEN ch"));
  auto notifier = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(notifier.Execute("NOTIFY ch, 'x'"));
}

// A transaction writes to three tablets, and the poller of one of them lags, which holds the CDC
// safe time below the transaction's commit. The walsender streams none of the transaction, nor what
// commits after it, while the rest of it is already in the CDC table. Once the poller catches up,
// the transaction comes whole, before what committed after it.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderHoldsAtSafeTimeWhileTabletLags) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_EQ(t1.tablet_ids.size(), 3);

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  PausePollerOf(t1.tablet_ids[0]);
  ASSERT_OK(InsertRows(conn, "t1", 100, 199));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t2"))));
  // The other tablets' part of the transaction is in the CDC table, but not all of it.
  const auto txn_filter =
      Format("$0 AND ($1)::int >= 100", t1.filter, Int32Value("after", kIdAttnum));
  ASSERT_OK(WaitForChanges(conn, 1, txn_filter));
  ASSERT_LT(ASSERT_RESULT(CountChanges(conn, txn_filter)), 100);
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(ReadOutput(out_file)), kFirst);

  ResumePollers();
  std::string output;
  std::vector<std::set<int>> streamed;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        output = VERIFY_RESULT(ReadOutput(out_file));
        streamed = InsertedIdsByTransaction(output, "t1");
        return streamed.size() >= 3;
      },
      kTimeout, "Wait for the held transactions to be streamed"));
  // The insert into t2 is the third transaction, with no row of t1.
  ASSERT_EQ(streamed, (std::vector<std::set<int>>{{1}, IdRange(100, 199), {}}));
  const std::string kLast =
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n";
  ASSERT_TRUE(output.ends_with(kLast)) << output;
  // Nothing else follows.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(ReadOutput(out_file)), output);

  ASSERT_OK(recvlogical->Kill(SIGINT));
  ASSERT_OK(recvlogical->Wait());
}

// Without the CDC table, the master creates no pg_yb_cdc_changes and runs no pollers.
class CDCSDKCdcTableOffTest : public CDCSDKCdcTableReaderTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableReaderTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_cdc_table) = false;
  }
};

// yb_use_table_based_cdc without the CDC table fails the walsender with an error that says so.
TEST_F(CDCSDKCdcTableOffTest, UseTableBasedCdcNeedsTheCdcTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('slot1', 'test_decoding', false, false, "
      "false, 'HYBRID_TIME')"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(*) FROM pg_class WHERE relname = '$0'",
          master::kPgYbCdcChangesTableName))),
      0);
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(RecvlogicalError("slot1", kTestDecodingArgs, "-c yb_use_table_based_cdc=on")),
      "yb_use_table_based_cdc requires the CDC table");
}

// Decision: the walsender streams the CDC table only with transactional DDL, table-level locks
// and yb_enable_replication_slot_transactional_ddl all on. With any of them off, it fails with an
// error that says so. The parameter is (transactional DDL, table-level locks,
// yb_enable_replication_slot_transactional_ddl).
class CDCSDKCdcTableDdlModeMixTest
    : public CDCSDKCdcTableReaderTest,
      public testing::WithParamInterface<std::tuple<bool, bool, bool>> {
 public:
  void SetUp() override {
    CDCSDKCdcTableReaderTest::SetUp();
    const auto [txn_ddl, table_locks, replication_txn_ddl] = GetParam();
    ToggleDDLMode(/* use_legacy= */ !txn_ddl);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = table_locks;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) =
        replication_txn_ddl;
  }
};

INSTANTIATE_TEST_CASE_P(
    Mode, CDCSDKCdcTableDdlModeMixTest,
    ::testing::Values(
        std::make_tuple(true, true, false), std::make_tuple(true, false, true),
        std::make_tuple(false, false, true), std::make_tuple(false, false, false)),
    [](const testing::TestParamInfo<std::tuple<bool, bool, bool>>& info) {
      return std::string(std::get<0>(info.param) ? "TransactionalDdl" : "LegacyDdl") +
             (std::get<1>(info.param) ? "TableLocks" : "NoTableLocks") +
             (std::get<2>(info.param) ? "ReplicationTxnDdlOn" : "ReplicationTxnDdlOff");
    });

TEST_P(CDCSDKCdcTableDdlModeMixTest, WalsenderRefusesMode) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(RecvlogicalError("slot1", kTestDecodingArgs)),
      "streaming from the CDC table requires transactional DDL, table-level locks and "
      "transactional DDL replication");
}

// A walsender asked for a part of a table's hash range would stream all of it, so it is refused.
TEST_F(CDCSDKCdcTableWalsenderTest, HashRangeIsRefused) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_consistent_replication_from_hash_range) = true;
  ASSERT_RESULT(SetUpStreamedTable());
  auto args = kTestDecodingArgs;
  args.push_back("--option=hash_range=0,32768");
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(RecvlogicalError("slot1", args)),
      "streaming from the CDC table does not support the hash_range option");
}

// The configurations that the CDC table does not stream fail with an error that says why: a slot
// whose LSN type is not HYBRID_TIME, and the SQL functions that read a slot.
TEST_F(CDCSDKCdcTableWalsenderTest, UnsupportedSlotUsesFail) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('slot2', 'test_decoding', false, false, "
      "false, 'SEQUENCE')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(RecvlogicalError("slot2")),
      "streaming from the CDC table requires a replication slot with LSN type HYBRID_TIME");
  // Otherwise the functions fail before they get to the slot.
  ASSERT_OK(conn.Execute("SET yb_enable_replication_slot_query_api = true"));
  for (const auto* function : {"pg_logical_slot_get_changes", "pg_logical_slot_peek_changes"}) {
    const auto result =
        conn.FetchFormat("SELECT * FROM $0('slot1', NULL, NULL)", function);
    ASSERT_NOK(result) << function;
    ASSERT_STR_CONTAINS(
        result.status().ToString(),
        "streaming from the CDC table is only supported on a walsender connection");
  }
}

}  // namespace yb::cdc
