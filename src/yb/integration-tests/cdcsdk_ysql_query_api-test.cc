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
#include "yb/util/random_util.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/yb_pg_errcodes.h"

DECLARE_bool(disable_global_object_locks);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(ysql_yb_enable_replication_slot_query_api_safe_time);

namespace yb {
namespace cdc {

class CDCSDKYsqlQueryApiTest : public CDCSDKYsqlTest {
 public:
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

  // Creates test_table and a HYBRID_TIME slot whose virtual WAL sessions poll one tablet per
  // response. Each session then starts with more empty responses than the three the query API
  // functions used to stop after, as when it has to catch up from an old restart time.
  Result<pgwrapper::PGConn> SetUpSlotWithSlowStart() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_vwal_tablets_to_poll_batch_size) = 1;
    RETURN_NOT_OK(SetUpWithParams(3, 1, false, true));
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE test_table (id int PRIMARY KEY) SPLIT INTO 6 TABLETS"));
    RETURN_NOT_OK(conn.Fetch(
        "SELECT * FROM pg_create_logical_replication_slot("
        "'test_slot', 'test_decoding', false, false, false, 'HYBRID_TIME')"));
    return conn;
  }

  // Makes every GetChanges request fail with an error that the virtual WAL retries.
  void SetGetChangesFails(bool fails) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_simulate_error_for_get_changes) =
        fails ? TestSimulateErrorCode::PeerNotReadyToServe : -1;
  }

  // The rows a get or peek of test_slot returns, without BEGIN and COMMIT.
  Result<std::vector<std::string>> InsertsFrom(
      pgwrapper::PGConn* conn, const std::string& function, const std::string& upto_lsn = "NULL",
      const std::string& upto_nchanges = "NULL") {
    return conn->FetchRows<std::string>(Format(
        "SELECT substring(data FROM 'INSERT.*') FROM $0('test_slot', $1, $2, "
        "'include-xids', '0', 'skip-empty-xacts', '1') WHERE data LIKE '%INSERT%'",
        function, upto_lsn, upto_nchanges));
  }

  Result<xrepl::StreamId> SlotStreamId(pgwrapper::PGConn* conn, const std::string& slot) {
    return xrepl::StreamId::FromString(VERIFY_RESULT(conn->FetchRow<std::string>(Format(
        "SELECT yb_stream_id FROM pg_replication_slots WHERE slot_name = '$0'", slot))));
  }

  Result<uint64_t> SlotRestartTime(
      pgwrapper::PGConn* conn, const std::string& slot = "test_slot") {
    auto stream_id = VERIFY_RESULT(SlotStreamId(conn, slot));
    auto slot_entry = VERIFY_RESULT(ReadSlotEntryFromStateTable(stream_id));
    SCHECK(slot_entry, NotFound, "no slot entry");
    return slot_entry->record_id_commit_time.ToUint64();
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

// A call returns every transaction committed before it, however many empty responses its virtual
// WAL session starts with.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallReturnsEverythingCommittedBeforeIt) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());

  std::vector<std::string> expected;
  for (int i = 1; i <= 5; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0)", i));
    expected.push_back(Format("INSERT: id[integer]:$0", i));
    ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")), expected);
  }
  ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")), expected);
  ASSERT_TRUE(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")).empty());
}

// Until the AutoFlag is promoted, a call stops at the third empty response in a row.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallStopsAtEmptyResponsesWithoutSafeTime) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_query_api_safe_time) = false;
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());

  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));
  ASSERT_TRUE(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")).empty());
}

// A get that finds nothing to return moves the slot's restart time past the start of the call. The
// restart time a session persists by itself, at its first response, is still the old one here.
TEST_F(CDCSDKYsqlQueryApiTest, TestIdleGetMovesRestartTime) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());

  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));
  ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")).size(), 1);

  const auto before_get = HybridTime::FromMicros(GetCurrentTimeMicros()).ToUint64();
  ASSERT_LT(ASSERT_RESULT(SlotRestartTime(&conn)), before_get);
  ASSERT_TRUE(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")).empty());
  ASSERT_GT(ASSERT_RESULT(SlotRestartTime(&conn)), before_get);

  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2)"));
  ASSERT_EQ(
      ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")),
      std::vector<std::string>{"INSERT: id[integer]:2"});
}

// A get up to the end of one transaction leaves the next one in the slot.
TEST_F(CDCSDKYsqlQueryApiTest, TestGetUptoLsnKeepsLaterTransactions) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());

  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2)"));
  // The first COMMIT row carries the end of its transaction.
  const auto first_end = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT min(lsn)::text FROM pg_logical_slot_peek_changes('test_slot', NULL, NULL, "
      "'skip-empty-xacts', '1') WHERE data LIKE 'COMMIT%'"));

  ASSERT_EQ(
      ASSERT_RESULT(InsertsFrom(
          &conn, "pg_logical_slot_get_changes", Format("'$0'", first_end))),
      std::vector<std::string>{"INSERT: id[integer]:1"});
  ASSERT_EQ(
      ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")),
      std::vector<std::string>{"INSERT: id[integer]:2"});
}

// The CDC service gives up on an open transaction's status a little before statement_timeout. The
// call reports that as the timeout, not as an internal error.
TEST_F(CDCSDKYsqlQueryApiTest, TestTimeoutWithOpenTransactionIsQueryCanceled) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());
  auto open_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(open_conn.Execute("BEGIN"));
  ASSERT_OK(open_conn.Execute("INSERT INTO test_table VALUES (1)"));
  // Longer than cdc_resolve_intent_lag_threshold_ms, after which that status is asked for.
  SleepFor(MonoDelta::FromSeconds(1));

  // Too short for the call to read any WAL (cdcsdk_wal_reads_deadline_buffer_secs).
  ASSERT_OK(conn.Execute("SET statement_timeout = '3s'"));
  const auto result = InsertsFrom(&conn, "pg_logical_slot_peek_changes");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().ToString(), "canceling statement due to statement timeout");
  ASSERT_EQ(PgsqlError(result.status()), YBPgErrorCode::YB_PG_QUERY_CANCELED);

  ASSERT_OK(open_conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("RESET statement_timeout"));
  ASSERT_EQ(
      ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")),
      std::vector<std::string>{"INSERT: id[integer]:1"});
}

// A call asks again after a CDC error that a retry can get past, also when the error comes before
// the session's first safe time.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallAsksAgainAfterRetryableError) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));
  const std::vector<std::string> expected{"INSERT: id[integer]:1"};

  SetGetChangesFails(true);
  {
    TestThreadHolder threads;
    threads.AddThreadFunctor([this] {
      SleepFor(MonoDelta::FromSeconds(1));
      SetGetChangesFails(false);
    });
    ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")), expected);
  }

  // Errors at any point of a session, which takes one request for each of the six tablets.
  TestThreadHolder threads;
  threads.AddThreadFunctor([this, &stop = threads.stop_flag()] {
    for (bool fails = true; !stop.load(); fails = !fails) {
      SetGetChangesFails(fails);
      SleepFor(MonoDelta::FromMilliseconds(RandomUniformInt(1, 20)));
    }
    SetGetChangesFails(false);
  });
  for (int i = 0; i < 30; ++i) {
    ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")), expected);
  }
  ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")), expected);
  ASSERT_TRUE(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_get_changes")).empty());
}

// While such an error lasts, a call still reacts to statement_timeout and to a cancel request.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallThatAsksAgainCanBeStopped) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());
  auto other_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));
  SetGetChangesFails(true);

  ASSERT_OK(conn.Execute("SET statement_timeout = '2s'"));
  auto result = InsertsFrom(&conn, "pg_logical_slot_peek_changes");
  ASSERT_NOK_STR_CONTAINS(result, "canceling statement due to statement timeout");
  ASSERT_EQ(PgsqlError(result.status()), YBPgErrorCode::YB_PG_QUERY_CANCELED);

  ASSERT_OK(conn.Execute("RESET statement_timeout"));
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  TestThreadHolder threads;
  threads.AddThreadFunctor([&other_conn, pid] {
    SleepFor(MonoDelta::FromSeconds(1));
    ASSERT_TRUE(ASSERT_RESULT(
        other_conn.FetchRow<bool>(Format("SELECT pg_cancel_backend($0)", pid))));
  });
  result = InsertsFrom(&conn, "pg_logical_slot_peek_changes");
  ASSERT_NOK_STR_CONTAINS(result, "canceling statement due to user request");

  SetGetChangesFails(false);
  ASSERT_EQ(ASSERT_RESULT(InsertsFrom(&conn, "pg_logical_slot_peek_changes")).size(), 1);
}

// An empty response without a safe time still fails the call if it doesn't ask for a retry.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallFailsWithoutSafeTime) {
  auto conn = ASSERT_RESULT(SetUpSlotWithSlowStart());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_update_restart_time_when_nothing_to_stream) = false;
  ASSERT_NOK_STR_CONTAINS(
      InsertsFrom(&conn, "pg_logical_slot_peek_changes"),
      "cannot tell whether all logical slot changes have been read");
}

// An error that no retry gets past fails the call.
TEST_F(CDCSDKYsqlQueryApiTest, TestCallReportsPermanentError) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_enable_intra_transactional_before_image) = false;
  ASSERT_OK(SetUpWithParams(3, 1, false, true));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id int PRIMARY KEY, name text)"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'test_decoding')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'a')"));
  ASSERT_OK(conn.Execute("UPDATE test_table SET name = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_NOK_STR_CONTAINS(
      InsertsFrom(&conn, "pg_logical_slot_peek_changes"), "Failed to get the beforeimage");
}

}  // namespace cdc
}  // namespace yb
