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

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_state_table.h"
#include "yb/common/pgsql_error.h"
#include "yb/integration-tests/cdcsdk_ysql_test_base.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/yb_pg_errcodes.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_bool(disable_global_object_locks);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);

namespace yb {
namespace cdc {

class CDCSDKYsqlQueryApiTest : public CDCSDKYsqlTest {
 public:
  // Message type, relation OID, 'N', number of columns, 't' and the value's length.
  static constexpr int kInsertIdOffset = 1 + 4 + 1 + 2 + 1 + 4;

  void SetUp() override {
    CDCSDKYsqlTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_consumption) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_query_api) = true;
    // The query API needs object locking, which is off by default in debug builds.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
  }

  // Creates a slot, runs setup_stmt if given, then expects each query API function to fail with
  // the object locking guard error.
  void AssertQueryApiUnavailable(pgwrapper::PGConn* conn, const std::string& setup_stmt = "") {
    ASSERT_OK(conn->Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
    ASSERT_OK(conn->Fetch(
        "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'test_decoding')"));
    if (!setup_stmt.empty()) {
      ASSERT_OK(conn->Execute(setup_stmt));
    }

    for (const auto* function : {
             "pg_logical_slot_get_changes", "pg_logical_slot_peek_changes",
             "pg_logical_slot_get_binary_changes", "pg_logical_slot_peek_binary_changes"}) {
      auto result = conn->FetchFormat("SELECT * FROM $0('test_slot', NULL, NULL)", function);
      ASSERT_NOK(result) << function;
      ASSERT_STR_CONTAINS(
          result.status().message().ToBuffer(),
          "The current transaction does not use global object locks");
    }
  }

  // Starts streaming test_pub from the slot with pgoutput.
  Result<pgwrapper::PGConnPtr> StartReplication(const std::string& slot) {
    const auto conn_str = Format(
        "host=$0 port=$1 dbname=$2 user=postgres replication=database",
        test_cluster_.pg_host_port_.host(), test_cluster_.pg_host_port_.port(),
        test_namespace_name);
    pgwrapper::PGConnPtr repl_conn(PQconnectdb(conn_str.c_str()));
    SCHECK_EQ(PQstatus(repl_conn.get()), CONNECTION_OK, IllegalState,
              PQerrorMessage(repl_conn.get()));
    pgwrapper::PGResultPtr start(PQexec(
        repl_conn.get(),
        Format("START_REPLICATION SLOT $0 LOGICAL 0/0 (proto_version '1', "
               "publication_names 'test_pub')", slot).c_str()));
    SCHECK_EQ(PQresultStatus(start.get()), PGRES_COPY_BOTH, IllegalState,
              PQerrorMessage(repl_conn.get()));
    return repl_conn;
  }

  // The ids that a peek of test_slot returns for the rows inserted into the tables of a
  // publication, each of which has a single int column.
  Result<std::vector<std::string>> PeekIds(
      pgwrapper::PGConn* conn, const std::string& publication = "test_pub") {
    // An Insert message has kInsertIdOffset bytes before the value.
    return conn->FetchRows<std::string>(Format(
        "SELECT convert_from(substring(data FROM $0), 'UTF8') "
        "FROM pg_logical_slot_peek_binary_changes('test_slot', NULL, NULL, 'proto_version', '1', "
        "'publication_names', '$1') WHERE get_byte(data, 0) = ascii('I')",
        kInsertIdOffset + 1, publication));
  }

  // The next ids that a new walsender streams from the slot.
  Result<std::vector<std::string>> StreamedIds(const std::string& slot, size_t count) {
    constexpr int kHeaderSize = 25;
    auto repl_conn = VERIFY_RESULT(StartReplication(slot));
    std::vector<std::string> ids;
    const auto deadline = CoarseMonoClock::now() + MonoDelta::FromSeconds(30 * kTimeMultiplier);
    while (ids.size() < count && CoarseMonoClock::now() < deadline) {
      SleepFor(MonoDelta::FromMilliseconds(20));
      SCHECK_EQ(PQconsumeInput(repl_conn.get()), 1, IllegalState, PQerrorMessage(repl_conn.get()));
      char* buffer = nullptr;
      int length;
      while ((length = PQgetCopyData(repl_conn.get(), &buffer, /* async= */ 1)) > 0) {
        std::unique_ptr<char, decltype(&PQfreemem)> holder(buffer, &PQfreemem);
        if (buffer[0] == 'w' && buffer[kHeaderSize] == 'I') {
          ids.emplace_back(
              buffer + kHeaderSize + kInsertIdOffset, length - kHeaderSize - kInsertIdOffset);
        }
      }
      SCHECK_EQ(length, 0, IllegalState, PQerrorMessage(repl_conn.get()));
    }
    return ids;
  }

  // Creates test_slot, and then changes 1, 2 and 3: 1 is in a table that was truncated since, and 3
  // in one that was dropped since. dropped_oid is the OID of that table.
  Result<pgwrapper::PGConn> SetUpSlotWithHiddenTables(PgOid* dropped_oid = nullptr) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_default_replica_identity) = "DEFAULT";
    RETURN_NOT_OK(SetUpWithParams(3, 1, false, true));
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE truncated (id int PRIMARY KEY)"));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE dropped (id int PRIMARY KEY)"));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION test_pub FOR TABLE truncated, dropped"));
    // Fails for the second change.
    RETURN_NOT_OK(conn.Execute(
        "CREATE PUBLICATION failing_pub FOR TABLE truncated WHERE (1 / (id - 2) < 1)"));
    // Takes many seconds for each change, but can be canceled.
    std::string slow_filter = "id > 0";
    for (int i = 0; i < 20; ++i) {
      slow_filter += Format(" AND factorial(id + $0) > 0", 32000 + i);
    }
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE PUBLICATION slow_pub FOR TABLE truncated WHERE ($0)", slow_filter));
    for (const auto* slot : {"test_slot", "stream_slot"}) {
      RETURN_NOT_OK(conn.FetchFormat(
          "SELECT * FROM pg_create_logical_replication_slot("
          "'$0', 'pgoutput', false, false, false, 'HYBRID_TIME')", slot));
    }
    if (dropped_oid) {
      *dropped_oid = VERIFY_RESULT(
          conn.FetchRow<pgwrapper::PGOid>("SELECT 'dropped'::regclass::oid"));
    }
    RETURN_NOT_OK(conn.Execute("INSERT INTO truncated VALUES (1)"));
    RETURN_NOT_OK(conn.Execute("TRUNCATE truncated"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO truncated VALUES (2)"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO dropped VALUES (3)"));
    // A table in a publication can't be dropped.
    RETURN_NOT_OK(conn.Execute("ALTER PUBLICATION test_pub DROP TABLE dropped"));
    RETURN_NOT_OK(conn.Execute("DROP TABLE dropped"));
    return conn;
  }

  // pg_logical_slot_get_changes pins catalog reads to a past time and resets the pin before it
  // returns. Inside a transaction block the backend does not refresh its catalog version at the
  // next statement, so a statement after get_changes in the same block must not fail with
  // MISMATCHED_SCHEMA and must read at the current time.
  void TestGetChangesInTransactionBlock() {
    ASSERT_OK(SetUpWithParams(3, 1, false, true));

    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
    ASSERT_OK(conn.Fetch(
        "SELECT * FROM pg_create_logical_replication_slot('txn_block_slot', 'test_decoding')"));
    ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'a')"));
    ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 'b')"));

    ASSERT_OK(conn.Execute("BEGIN"));
    // upto_nchanges = 3 consumes only the first INSERT's transaction (BEGIN + INSERT + COMMIT).
    auto changes = ASSERT_RESULT(conn.FetchRows<std::string>(
        "SELECT data FROM pg_logical_slot_get_changes("
        "'txn_block_slot', NULL, 3, 'include-xids', '0', 'skip-empty-xacts', '1')"));
    ASSERT_EQ(changes, (decltype(changes){
        "BEGIN",
        "table public.test_table: INSERT: id[integer]:1 name[text]:'a'",
        "COMMIT",
    }));

    auto ids = ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT id FROM test_table ORDER BY id"));
    ASSERT_EQ(ids, (decltype(ids){1, 2}));
    ASSERT_OK(conn.Execute("COMMIT"));
  }
};

// Verify that the GUC yb_enable_replication_slot_query_api gates all 4 SQL functions.
TEST_F(CDCSDKYsqlQueryApiTest, TestQueryApiGucGuard) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'test_decoding')"));

  ASSERT_OK(conn.Execute("SET yb_enable_replication_slot_query_api = false"));

  auto assert_query_api_unavailable = [&](const std::string& query) {
    auto result = conn.Fetch(query);
    ASSERT_NOK(result);
    ASSERT_NE(
        result.status().message().AsStringView().find(
            "getting logical slot changes is unavailable"),
        std::string::npos)
        << result.status().message();
  };

  assert_query_api_unavailable(
      "SELECT * FROM pg_logical_slot_get_changes('test_slot', NULL, NULL)");
  assert_query_api_unavailable(
      "SELECT * FROM pg_logical_slot_peek_changes('test_slot', NULL, NULL)");
  assert_query_api_unavailable(
      "SELECT * FROM pg_logical_slot_get_binary_changes('test_slot', NULL, NULL)");
  assert_query_api_unavailable(
      "SELECT * FROM pg_logical_slot_peek_binary_changes('test_slot', NULL, NULL)");
}

// Verify that the query API is unavailable without object locking.
TEST_F(CDCSDKYsqlQueryApiTest, TestQueryApiObjectLockingGuard) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = false;
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(AssertQueryApiUnavailable(&conn));
}

// Verify that the query API is unavailable when object locks are taken only locally.
TEST_F(CDCSDKYsqlQueryApiTest, TestQueryApiGlobalObjectLocksDisabledGuard) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_disable_global_object_locks) = true;
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(AssertQueryApiUnavailable(&conn));
}

// Verify that the query API is unavailable in a transaction that reads at yb_read_time, which
// takes no object locks.
TEST_F(CDCSDKYsqlQueryApiTest, TestQueryApiYbReadTimeGuard) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  auto now_us = ASSERT_RESULT(
      conn.FetchRow<int64_t>("SELECT (EXTRACT(EPOCH FROM now()) * 1000000)::bigint"));
  ASSERT_NO_FATALS(AssertQueryApiUnavailable(&conn, Format("SET yb_read_time TO $0", now_us)));
}

// Verify peek vs get semantics with test_decoding (text output).
TEST_F(CDCSDKYsqlQueryApiTest, TestTextPeekAndGet) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('text_slot', 'test_decoding')"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'hello')"));

  // Peek returns rows: test_decoding emits BEGIN + INSERT + COMMIT = 3 rows.
  auto peek1 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_peek_changes('text_slot', NULL, NULL)"));
  auto peek1_rows = PQntuples(peek1.get());
  ASSERT_EQ(peek1_rows, 3);

  // Peek again -- same rows (no advancement).
  auto peek2 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_peek_changes('text_slot', NULL, NULL)"));
  ASSERT_EQ(PQntuples(peek2.get()), peek1_rows);

  // Get consumes and advances.
  auto get1 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_get_changes('text_slot', NULL, NULL)"));
  ASSERT_EQ(PQntuples(get1.get()), 3);

  // Get again -- should be empty since checkpoint advanced.
  auto get2 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_get_changes('text_slot', NULL, NULL)"));
  ASSERT_EQ(PQntuples(get2.get()), 0);
}

// Verify binary peek/get with pgoutput plugin.
TEST_F(CDCSDKYsqlQueryApiTest, TestBinaryPeekAndGet) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('bin_slot', 'pgoutput', false)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'hello')"));

  // Peek binary returns rows with bytea data.
  // pgoutput binary message count can vary (relation messages, type messages, etc.),
  // so we only assert > 0 here instead of an exact count.
  auto peek = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_peek_binary_changes("
      "'bin_slot', NULL, NULL, 'proto_version', '1', 'publication_names', 'pub')"));
  auto peek_rows = PQntuples(peek.get());
  ASSERT_GT(peek_rows, 0);

  // Get binary consumes -- should return same count as peek.
  auto get1 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_get_binary_changes("
      "'bin_slot', NULL, NULL, 'proto_version', '1', 'publication_names', 'pub')"));
  ASSERT_EQ(PQntuples(get1.get()), peek_rows);

  // Get binary again -- empty after advancement.
  auto get2 = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_get_binary_changes("
      "'bin_slot', NULL, NULL, 'proto_version', '1', 'publication_names', 'pub')"));
  ASSERT_EQ(PQntuples(get2.get()), 0);
}

// Verify no-records case returns empty result quickly.
TEST_F(CDCSDKYsqlQueryApiTest, TestNoRecordsReturnsEmpty) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('empty_slot', 'test_decoding')"));

  // No inserts -- should return 0 rows.
  auto result = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_get_changes('empty_slot', NULL, NULL)"));
  ASSERT_EQ(PQntuples(result.get()), 0);
}

// Verify upto_nchanges limits the number of returned rows.
TEST_F(CDCSDKYsqlQueryApiTest, TestUptoNchangesLimit) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('limit_slot', 'test_decoding')"));

  for (int i = 1; i <= 5; i++) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 'row$0')", i));
  }

  // Fetch all without limit: 5 auto-commit INSERTs * 3 rows each
  // (BEGIN + INSERT + COMMIT) = 15 rows.
  auto all = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_peek_changes('limit_slot', NULL, NULL)"));
  auto total_rows = PQntuples(all.get());
  ASSERT_EQ(total_rows, 15);

  // Fetch with upto_nchanges = 2. YB delivers whole transactions atomically, so the
  // actual count may slightly exceed the hint but must be less than the unlimited total.
  auto limited = ASSERT_RESULT(conn.Fetch(
      "SELECT * FROM pg_logical_slot_peek_changes('limit_slot', NULL, 2)"));
  ASSERT_GT(PQntuples(limited.get()), 0);
  ASSERT_LT(PQntuples(limited.get()), total_rows);
}

// Verify pg_logical_slot_get_changes does not leave yb_read_time set in the
// session. After get_changes consumes txn1, a normal SELECT must read at
// current time (seeing txn2's insert), and a follow-up get_changes must still
// be able to pick up txn2 via InitVirtualWal re-establishing yb_read_time.
TEST_F(CDCSDKYsqlQueryApiTest, TestMultiStatementTransaction) {
  ASSERT_OK(SetUpWithParams(3, 1, false, true));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // Use an extra non-PK column (name) that is NOT touched by the UPDATE. With
  // packed rows enabled, an UPDATE that modifies all non-PK columns is emitted
  // as an INSERT by CDC. Leaving one column untouched forces the UPDATE path.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (id int PRIMARY KEY, val int, name text)"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('txn_slot', 'test_decoding')"));

  // Txn 1: multi-statement (BEGIN + 2 INSERTs + 1 UPDATE + COMMIT = 5 rows).
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 10, 'a')"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 20, 'b')"));
  ASSERT_OK(conn.Execute("UPDATE test_table SET val = 11 WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));

  // Txn 2: single auto-commit insert.
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (3, 3, 'c')"));

  // First get_changes: upto_nchanges=5 consumes exactly txn1 (test_decoding
  // emits 5 rows for txn1: BEGIN + 2 INSERTs + 1 UPDATE + COMMIT).
  auto txn1 = ASSERT_RESULT(conn.FetchRows<std::string>(
      "SELECT data FROM pg_logical_slot_get_changes("
      "'txn_slot', NULL, 5, 'include-xids', '0', 'skip-empty-xacts', '1')"));
  ASSERT_EQ(txn1, (decltype(txn1){
      "BEGIN",
      "table public.test_table: INSERT: id[integer]:1 val[integer]:10 name[text]:'a'",
      "table public.test_table: INSERT: id[integer]:2 val[integer]:20 name[text]:'b'",
      "table public.test_table: UPDATE: id[integer]:1 val[integer]:11 "
          "name[text]:unchanged-toast-datum",
      "COMMIT",
  }));

  // Verify yb_read_time set by get_changes was reset. The SELECT must read at
  // current time (3 rows: txn1's two rows + txn2's INSERT). If yb_read_time
  // wasn't reset, the SELECT would read at the historical time pinned by
  // get_changes (post-txn1, pre-txn2) and return only 2 rows.
  auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t, std::string>(
      "SELECT * FROM test_table ORDER BY id")));
  ASSERT_EQ(rows, (decltype(rows){{1, 11, "a"}, {2, 20, "b"}, {3, 3, "c"}}));

  // Second get_changes: InitVirtualWal re-establishes yb_read_time and pulls txn2.
  auto txn2 = ASSERT_RESULT(conn.FetchRows<std::string>(
      "SELECT data FROM pg_logical_slot_get_changes("
      "'txn_slot', NULL, NULL, 'include-xids', '0', 'skip-empty-xacts', '1')"));
  ASSERT_EQ(txn2, (decltype(txn2){
      "BEGIN",
      "table public.test_table: INSERT: id[integer]:3 val[integer]:3 name[text]:'c'",
      "COMMIT",
  }));
}

TEST_F(CDCSDKYsqlQueryApiTest, TestGetChangesInTransactionBlock) {
  TestGetChangesInTransactionBlock();
}

// Without transactional DDL support, get_changes pins catalog reads with yb_read_time, which resets
// the backend's local catalog version.
TEST_F(CDCSDKYsqlQueryApiTest, TestGetChangesInTransactionBlockWithoutTransactionalDdl) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) = false;
  TestGetChangesInTransactionBlock();
}

// The changes of a table that was truncated or dropped since are returned, also when no cache has
// the table any more. A walsender always sends them.
TEST_F(CDCSDKYsqlQueryApiTest, TestChangesOfHiddenTables) {
  auto conn = ASSERT_RESULT(SetUpSlotWithHiddenTables());
  const std::vector<std::string> expected{"1", "2", "3"};
  // A new catalog version clears the table caches.
  auto clear_table_caches = [&conn] {
    ASSERT_OK(conn.Execute("CREATE TABLE other (id int)"));
    ASSERT_OK(conn.Execute("DROP TABLE other"));
  };

  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(clear_table_caches());
    ASSERT_EQ(ASSERT_RESULT(PeekIds(&conn)), expected);
  }
  ASSERT_NO_FATALS(clear_table_caches());
  ASSERT_EQ(ASSERT_RESULT(StreamedIds("stream_slot", expected.size())), expected);
}

// Only a slot function's own conversion of changes sees hidden tables. The caller's other queries
// don't, whether the function succeeds, fails or is canceled, and also in the same transaction.
TEST_F(CDCSDKYsqlQueryApiTest, TestHiddenTablesStayHiddenFromCaller) {
  PgOid dropped_oid = kPgInvalidOid;
  auto conn = ASSERT_RESULT(SetUpSlotWithHiddenTables(&dropped_oid));
  auto other_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

  auto look = [dropped_oid](pgwrapper::PGConn* c) -> Result<std::vector<std::string>> {
    std::vector<std::string> outcomes;
    RETURN_NOT_OK(c->Execute("SAVEPOINT look"));
    for (const auto& query : {
             std::string("SELECT string_agg(id::text, ',') FROM truncated"),
             std::string("SELECT count(*)::text FROM dropped"),
             Format("SELECT coalesce(yb_table_properties($0)::text, 'none')", dropped_oid),
             Format("SELECT coalesce(yb_get_range_split_clause($0), 'none')", dropped_oid),
             Format("SELECT coalesce(pg_table_size($0)::text, 'none')", dropped_oid)}) {
      auto result = c->FetchRow<std::string>(query);
      outcomes.push_back(result.ok() ? *result : result.status().message().ToBuffer());
      if (!result.ok()) {
        RETURN_NOT_OK(c->Execute("ROLLBACK TO look"));
      }
    }
    return outcomes;
  };
  // A session that never called a slot function.
  ASSERT_OK(other_conn.Execute("BEGIN"));
  const auto expected = ASSERT_RESULT(look(&other_conn));
  ASSERT_OK(other_conn.Execute("COMMIT"));
  LOG(INFO) << "Expected: " << AsString(expected);
  ASSERT_EQ(expected[0], "2");

  auto succeed = [&] { ASSERT_EQ(ASSERT_RESULT(PeekIds(&conn)).size(), 3); };
  auto fail = [&] {
    const auto result = PeekIds(&conn, "failing_pub");
    ASSERT_NOK(result);
    ASSERT_STR_CONTAINS(result.status().ToString(), "division by zero");
  };
  auto cancel = [&] {
    TestThreadHolder threads;
    threads.AddThreadFunctor([&other_conn, pid] {
      SleepFor(MonoDelta::FromSeconds(3 * kTimeMultiplier));
      ASSERT_OK(other_conn.FetchFormat("SELECT pg_cancel_backend($0)", pid));
    });
    const auto result = PeekIds(&conn, "slow_pub");
    threads.JoinAll();
    ASSERT_NOK(result);
    ASSERT_EQ(PgsqlError(result.status()), YBPgErrorCode::YB_PG_QUERY_CANCELED);
  };
  const std::vector<std::pair<std::string, std::function<void()>>> calls{
      {"success", succeed}, {"failure", fail}, {"cancel", cancel}};
  for (const auto& [name, call] : calls) {
    SCOPED_TRACE(name);
    ASSERT_NO_FATALS(call());
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_EQ(ASSERT_RESULT(look(&conn)), expected);
    ASSERT_OK(conn.Execute("COMMIT"));

    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Execute("SAVEPOINT call"));
    ASSERT_NO_FATALS(call());
    if (name != "success") {
      ASSERT_OK(conn.Execute("ROLLBACK TO call"));
    }
    ASSERT_EQ(ASSERT_RESULT(look(&conn)), expected);
    ASSERT_OK(conn.Execute("COMMIT"));
  }

  // Inside a function.
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION peek_and_look() RETURNS text LANGUAGE plpgsql AS $$"
      "DECLARE changes int; ids text; BEGIN "
      "SELECT count(*) INTO changes FROM pg_logical_slot_peek_binary_changes('test_slot', NULL, "
      "NULL, 'proto_version', '1', 'publication_names', 'test_pub') "
      "WHERE get_byte(data, 0) = ascii('I'); "
      "SELECT string_agg(id::text, ',') INTO ids FROM truncated; "
      "BEGIN EXECUTE 'SELECT * FROM dropped'; EXCEPTION WHEN undefined_table THEN "
      "RETURN format('%s changes, ids %s, no dropped', changes, ids); END; "
      "RETURN 'dropped is visible'; END $$"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT peek_and_look()")),
            "3 changes, ids 2, no dropped");
}

}  // namespace cdc
}  // namespace yb
