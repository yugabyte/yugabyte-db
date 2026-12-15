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

#include <gtest/gtest.h>

#include "yb/common/transaction.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_double(TEST_inject_read_restart_with_probability);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks);
DECLARE_int32(ysql_sequence_cache_minval);
DECLARE_bool(enable_wait_queues);

namespace yb::pgwrapper {

// Read restarts can also be injected artificially, without a concurrent writer,
// by asking the tablet server to report a spurious one.
class PgInjectReadRestartTest : public PgMiniTestBase {
 protected:
  static constexpr auto kSingleTabletQuery = "SELECT k FROM keys";
  static constexpr auto kFanOutQuery = "SELECT COUNT(*) FROM hashed_keys";

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    PgMiniTestBase::SetUp();
  }

  Result<PGConn> SetUpKeysTable() {
    auto setup_conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(setup_conn.Execute("CREATE TABLE keys (k INT, PRIMARY KEY(k ASC))"));
    RETURN_NOT_OK(setup_conn.Execute("INSERT INTO keys(k) SELECT GENERATE_SERIES(1, 10)"));
    RETURN_NOT_OK(setup_conn.Execute(
        "CREATE TABLE hashed_keys (k INT, PRIMARY KEY(k HASH)) SPLIT INTO 3 TABLETS"));
    RETURN_NOT_OK(setup_conn.Execute("INSERT INTO hashed_keys(k) SELECT GENERATE_SERIES(1, 10)"));

    auto read_conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(read_conn.Execute("SET yb_max_query_layer_retries = 0"));
    return read_conn;
  }
};

TEST_F(PgInjectReadRestartTest, RepeatableReadRestart) {
  auto read_conn = ASSERT_RESULT(SetUpKeysTable());
  ASSERT_OK(read_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // Pins the read time, so subsequent statements send it explicitly.
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM keys")), 10);

  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 1.0));
  ASSERT_NOK_STR_CONTAINS(
      read_conn.FetchRows<int32_t>(kSingleTabletQuery), "Restart read required");

  // The flag is runtime, so it can be scoped to individual statements.
  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 0.0));
  ASSERT_OK(read_conn.RollbackTransaction());

  // No restart is injected while the flag is unset.
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRows<int32_t>(kSingleTabletQuery)).size(), 10);
}

TEST_F(PgInjectReadRestartTest, RepeatableReadRestartOnWrite) {
  auto read_conn = ASSERT_RESULT(SetUpKeysTable());
  ASSERT_OK(read_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM keys")), 10);

  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 1.0));
  ASSERT_NOK_STR_CONTAINS(
      read_conn.Execute("DELETE FROM keys WHERE k = 1"), "Restart read required");

  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 0.0));
  ASSERT_OK(read_conn.RollbackTransaction());
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRows<int32_t>(kSingleTabletQuery)).size(), 10);
}

TEST_F(PgInjectReadRestartTest, DocDbPickedReadTimeRestartIsRetriedInDocDb) {
  auto read_conn = ASSERT_RESULT(SetUpKeysTable());
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRows<int32_t>("SELECT k FROM keys LIMIT 1")).size(), 1);

  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 1.0));
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRows<int32_t>(kSingleTabletQuery)).size(), 10);
}

TEST_F(PgInjectReadRestartTest, FanOutReadRestart) {
  auto read_conn = ASSERT_RESULT(SetUpKeysTable());
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRow<int64_t>(kFanOutQuery)), 10);

  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 1.0));
  ASSERT_NOK_STR_CONTAINS(read_conn.FetchRow<int64_t>(kFanOutQuery), "Restart read required");

  // No read restart error when one is not expected.
  ASSERT_OK(read_conn.Execute("SET yb_read_after_commit_visibility = relaxed"));
  ASSERT_EQ(ASSERT_RESULT(read_conn.FetchRow<int64_t>(kFanOutQuery)), 10);
}

// A whole-transaction retry must run the failed statement with a plan that is valid in the new
// transaction. This test drops the index the statement's plan scans between the two attempts and
// checks that the retry still returns the right row, as a fresh Bind would by planning a scan of
// the table.
//
// The DDL runs from inside the failed attempt, so no timing is involved: the statement's one-time
// filter calls drop_index_then_fail_first_call(), which on its first call drops the index through
// dblink (another session, which commits before dblink_exec returns) and then raises a retryable
// error (YB001, kAborted). On the retry, the call returns 1 and the scan runs.
//
// Table locks are off: with them on, the dblink session's DROP INDEX would wait for this
// transaction's lock on t while this transaction waits for dblink_exec. The flags that require
// table locks or DDL transaction blocks go off with them. The sequence cache is 1, so the
// sequence's last_value counts the attempts.
class PgRetryAfterConcurrentDdlTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_ddl_savepoint_support) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks) =
        false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_minval) = 1;
    PgMiniTestBase::SetUp();
  }
};

TEST_F(PgRetryAfterConcurrentDdlTest, DropIndexBetweenAttempts) {
  auto conn = ASSERT_RESULT(Connect());
  const auto dblink_conn_str = Format(
      "host=$0 port=$1 user=$2 dbname=yugabyte", pg_host_port().host(), pg_host_port().port(),
      PGConnSettings::kDefaultUser);
  ASSERT_OK(conn.Execute("CREATE EXTENSION dblink"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX t_v_idx ON t (v)"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 10) i"));
  ASSERT_OK(conn.Execute("CREATE SEQUENCE first_call CACHE 1"));
  // Stable, as in TestPgTransactionRestartCleanup: a volatile function would advance the command
  // id, and the statement would not be retried.
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE FUNCTION drop_index_then_fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS "
      "$$$$ BEGIN "
      "IF nextval('first_call') = 1 THEN "
      "PERFORM dblink_exec('$0', 'DROP INDEX t_v_idx'); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$$$",
      dblink_conn_str));

  static constexpr auto kQuery =
      "SELECT k FROM t WHERE v = $1 AND drop_index_then_fail_first_call() = 1";
  ASSERT_OK(conn.Execute("SET yb_max_query_layer_retries = 1"));
  ASSERT_OK(conn.Execute("SET enable_seqscan = off"));

  // Precondition: the plan scans the index, and the function is a one-time filter, so it runs
  // before the scan.
  auto plan = ASSERT_RESULT(conn.FetchAllAsString(
      "EXPLAIN (COSTS OFF) SELECT k FROM t WHERE v = 5 AND drop_index_then_fail_first_call() = 1"));
  ASSERT_STR_CONTAINS(plan, "t_v_idx");
  ASSERT_STR_CONTAINS(plan, "One-Time Filter");

  ASSERT_OK(conn.Prepare("q", kQuery));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  auto result = conn.FetchPrepared("q", {"5"});

  // Precondition: both attempts ran, and the index was gone before the second one. Checked from
  // another session, since an error leaves this transaction aborted.
  auto check_conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(check_conn.FetchRow<int64_t>("SELECT last_value FROM first_call")), 2);
  ASSERT_EQ(ASSERT_RESULT(check_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM pg_class WHERE relname = 't_v_idx'")), 0);

  // A fresh Bind would plan a scan of t and return k = 5.
  ASSERT_OK(result);
  ASSERT_EQ(ASSERT_RESULT(GetValue<int32_t>(result->get(), 0, 0)), 5);
  ASSERT_OK(conn.Execute("COMMIT"));
}

// A replayed message can fail where the original did not. The failed attempt drops table u, so
// the replayed Parse of the statement fails. That error is the reply to the client's Execute, and
// the connection stays in step for the next statements.
TEST_F(PgRetryAfterConcurrentDdlTest, ErrorDuringReplay) {
  auto conn = ASSERT_RESULT(Connect());
  const auto dblink_conn_str = Format(
      "host=$0 port=$1 user=$2 dbname=yugabyte", pg_host_port().host(), pg_host_port().port(),
      PGConnSettings::kDefaultUser);
  ASSERT_OK(conn.Execute("CREATE EXTENSION dblink"));
  ASSERT_OK(conn.Execute("CREATE TABLE u (k INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO u VALUES (1)"));
  ASSERT_OK(conn.Execute("CREATE SEQUENCE first_call CACHE 1"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE FUNCTION drop_table_then_fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS "
      "$$$$ BEGIN "
      "IF nextval('first_call') = 1 THEN "
      "PERFORM dblink_exec('$0', 'DROP TABLE u'); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$$$",
      dblink_conn_str));
  ASSERT_OK(conn.Execute("SET yb_max_query_layer_retries = 1"));

  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(conn.Prepare("q", "SELECT k FROM u WHERE drop_table_then_fail_first_call() = 1"));
  ASSERT_NOK_STR_CONTAINS(conn.FetchPrepared("q"), "relation \"u\" does not exist");
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 2")), 2);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT last_value FROM first_call")), 1);
}

// A whole-transaction retry replays the transaction's messages. These tests check which
// transactions get replayed: each one fails its statement's first attempt with a retryable error
// (YB001, kAborted) from fail_first_call(), whose sequence counts the attempts, and expects the
// retry to succeed. The sequence cache is 1, so last_value counts calls exactly; the function is
// stable, so it doesn't advance the command id, which would stop the retry.
class PgTransactionReplayTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_minval) = 1;
    PgMiniTestBase::SetUp();
  }

  Result<PGConn> ConnectWithFailFirstCall() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE SEQUENCE attempts CACHE 1"));
    RETURN_NOT_OK(conn.Execute(
        "CREATE FUNCTION fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS $$ BEGIN "
        "IF nextval('attempts') = 1 THEN "
        "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
        "END IF; "
        "RETURN 1; END $$"));
    RETURN_NOT_OK(conn.Execute("SET yb_max_query_layer_retries = 1"));
    RETURN_NOT_OK(conn.Execute("SET default_transaction_isolation = 'repeatable read'"));
    return conn;
  }

  static Result<int64_t> Attempts(PGConn& conn) {
    return conn.FetchRow<int64_t>("SELECT last_value FROM attempts");
  }

  // A plain libpq connection, for the protocol features PGConn does not offer: pipelines,
  // flush requests and fast-path calls.
  Result<PGConnPtr> ConnectLibpq() {
    const auto conn_str = Format(
        "host=$0 port=$1 user=$2 dbname=yugabyte", pg_host_port().host(), pg_host_port().port(),
        PGConnSettings::kDefaultUser);
    PGConnPtr conn(PQconnectdb(conn_str.c_str()));
    SCHECK_EQ(PQstatus(conn.get()), CONNECTION_OK, IllegalState, PQerrorMessage(conn.get()));
    for (const auto* setup : {"SET yb_max_query_layer_retries = 1",
                              "SET default_transaction_isolation = 'repeatable read'"}) {
      RETURN_NOT_OK(Exec(conn, setup));
    }
    return conn;
  }

  static Status Exec(PGConnPtr& conn, const char* query) {
    PGResultPtr res(PQexec(conn.get(), query));
    SCHECK_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK, IllegalState,
              PQresultErrorMessage(res.get()));
    return Status::OK();
  }

  // Each result up to the next pipeline Sync: a row's first value, or the status and error.
  static Result<std::vector<std::string>> ResultsUntilSync(PGConnPtr& conn) {
    std::vector<std::string> results;
    for (;;) {
      PGResultPtr res(PQgetResult(conn.get()));
      if (!res) {
        SCHECK_NE(PQstatus(conn.get()), CONNECTION_BAD, IllegalState, PQerrorMessage(conn.get()));
        continue;
      }
      const auto status = PQresultStatus(res.get());
      if (status == PGRES_PIPELINE_SYNC) {
        return results;
      }
      if (status == PGRES_TUPLES_OK) {
        results.push_back(PQgetvalue(res.get(), 0, 0));
      } else if (status == PGRES_COMMAND_OK) {
        results.push_back(PQcmdStatus(res.get()));
      } else if (status == PGRES_PIPELINE_ABORTED) {
        results.push_back("aborted");
      } else {
        results.push_back(PQresultErrorMessage(res.get()));
      }
    }
  }

  // Sends the queries as one libpq pipeline with one Sync, so no reply reaches the client before
  // the last statement ran. Returns each statement's result, or its error message, in order.
  Result<std::vector<std::string>> RunPipeline(const std::vector<std::string>& queries) {
    auto conn = VERIFY_RESULT(ConnectLibpq());
    SCHECK_EQ(PQenterPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    for (const auto& query : queries) {
      SCHECK_EQ(PQsendQueryParams(conn.get(), query.c_str(), 0, nullptr, nullptr, nullptr,
                                  nullptr, 0),
                1, IllegalState, PQerrorMessage(conn.get()));
    }
    SCHECK_EQ(PQpipelineSync(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    auto results = VERIFY_RESULT(ResultsUntilSync(conn));
    SCHECK_EQ(PQexitPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    return results;
  }
};

// An autocommit statement in a Query message commits inside that message. The next statement is
// a new transaction and must still be replayed.
TEST_F(PgTransactionReplayTest, AutocommitStatementAfterAnother) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  // Execute sends a Query message, which commits inside the message; Fetch would use the
  // extended protocol, which commits at Sync.
  ASSERT_OK(conn.Execute("SET application_name = 'replay'"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// The same after a transaction block that a Query message's COMMIT ended.
TEST_F(PgTransactionReplayTest, TransactionAfterCommittedOne) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// BEGIN's reply reached the client before the statement failed. The replay runs BEGIN again;
// its reply must not reach the client a second time, or every later reply on the connection
// would be matched to the wrong query.
TEST_F(PgTransactionReplayTest, BeginReplyNotRepeated) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 2")), 2);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// A later statement is not replayed: its error reaches the client, and the attempt is not
// repeated.
TEST_F(PgTransactionReplayTest, SecondStatementNotReplayed) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1")), 1);
  ASSERT_NOK_STR_CONTAINS(conn.FetchRow<int32_t>("SELECT fail_first_call()"), "injected kAborted");
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 1);
}

// The extended protocol: the statement is bound and executed inside the transaction, so the
// replay runs its Bind and Execute again, silently up to the Execute.
TEST_F(PgTransactionReplayTest, PreparedStatementInTransaction) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Prepare("q", "SELECT fail_first_call()"));
  ASSERT_OK(conn.Execute("BEGIN"));
  auto result = ASSERT_RESULT(conn.FetchPrepared("q"));
  ASSERT_EQ(ASSERT_RESULT(GetValue<int32_t>(result.get(), 0, 0)), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 2")), 2);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// A named statement prepared inside the transaction survives the abort, so the replayed Parse
// would fail with "already exists"; the replay drops the statement first.
TEST_F(PgTransactionReplayTest, NamedStatementPreparedInTransaction) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Prepare("q", "SELECT fail_first_call()"));
  auto result = ASSERT_RESULT(conn.FetchPrepared("q"));
  ASSERT_EQ(ASSERT_RESULT(GetValue<int32_t>(result.get(), 0, 0)), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// The same with no BEGIN, in the shape pgjdbc uses once it prepares a statement on the server:
// Parse of a named statement, Bind and Execute under one Sync, so in one implicit transaction.
TEST_F(PgTransactionReplayTest, NamedStatementPreparedInImplicitTransaction) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  auto conn = ASSERT_RESULT(ConnectLibpq());
  ASSERT_EQ(PQenterPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());
  ASSERT_EQ(PQsendPrepare(conn.get(), "s1", "SELECT fail_first_call()", 0, nullptr), 1)
      << PQerrorMessage(conn.get());
  ASSERT_EQ(PQsendQueryPrepared(conn.get(), "s1", 0, nullptr, nullptr, nullptr, 0), 1)
      << PQerrorMessage(conn.get());
  ASSERT_EQ(PQpipelineSync(conn.get()), 1) << PQerrorMessage(conn.get());
  const auto results = ASSERT_RESULT(ResultsUntilSync(conn));
  ASSERT_EQ(PQexitPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());
  ASSERT_EQ(results, (std::vector<std::string>{"", "1"}));
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 2);
}

// #39900: rows the failed attempt wrote to a temporary table are rolled back by the abort, so
// the retry doesn't write them twice.
TEST_F(PgTransactionReplayTest, TempTableRowsNotRepeated) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE tt (k INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO tt VALUES (1), (2 + fail_first_call())"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM tt WHERE k = 1")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM tt")), 2);
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// #37758: a SECURITY DEFINER function switches the user; the abort switches it back, so the
// session runs as its own user after the retry.
TEST_F(PgTransactionReplayTest, SecurityDefinerUserRestored) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("CREATE ROLE alice"));
  ASSERT_OK(conn.Execute("ALTER FUNCTION fail_first_call() SECURITY DEFINER"));
  ASSERT_OK(conn.Execute("GRANT USAGE ON SEQUENCE attempts TO alice"));
  ASSERT_OK(conn.Execute("SET ROLE alice"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT current_user::text")), "alice");
  ASSERT_OK(conn.Execute("RESET ROLE"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// #30540: PL/pgSQL's simple expressions belong to a resource owner the abort replaces; a later
// call in the same transaction must still work.
TEST_F(PgTransactionReplayTest, PlpgsqlAfterRetry) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 3);
}

// #36726: settings the failed attempt made are undone by the abort, so the retry doesn't see
// them.
TEST_F(PgTransactionReplayTest, FailedAttemptSettingNotLeaked) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION set_then_fail_first_call() RETURNS text LANGUAGE plpgsql STABLE AS $$ "
      "BEGIN "
      "IF nextval('attempts') = 1 THEN "
      "PERFORM set_config('replay.leak', 'failed attempt', true); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN coalesce(current_setting('replay.leak', true), ''); END $$"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT set_then_fail_first_call()")), "");
  ASSERT_OK(conn.Execute("COMMIT"));
}

// A session-level setting (not SET LOCAL) made by the failed attempt: the abort undoes it too,
// so the retry doesn't see it.
TEST_F(PgTransactionReplayTest, FailedAttemptSessionSettingNotLeaked) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION set_then_fail_first_call() RETURNS text LANGUAGE plpgsql STABLE AS $$ "
      "BEGIN "
      "IF nextval('attempts') = 1 THEN "
      "PERFORM set_config('replay.leak', 'failed attempt', false); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN coalesce(current_setting('replay.leak', true), ''); END $$"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT set_then_fail_first_call()")), "");
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT coalesce(current_setting('replay.leak', true), '')")), "");
}

// BEGIN and the statement in one pipeline: nothing reached the client before the failure. The
// replay must still answer each message once, in order.
TEST_F(PgTransactionReplayTest, PipelinedBeginAndStatement) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  auto results = ASSERT_RESULT(RunPipeline(
      {"BEGIN", "SELECT fail_first_call()", "SELECT 2", "COMMIT"}));
  ASSERT_EQ(results, (std::vector<std::string>{"BEGIN", "1", "2", "COMMIT"}));
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 2);
}

// #33921, #36679: a statement after an earlier one in the same pipeline (here SAVEPOINT) is not
// replayed. The client gets the real error, not a later "savepoint does not exist".
TEST_F(PgTransactionReplayTest, PipelinedSavepointNotLost) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  auto results = ASSERT_RESULT(RunPipeline(
      {"BEGIN", "SAVEPOINT s", "SELECT fail_first_call()", "RELEASE SAVEPOINT s", "COMMIT"}));
  ASSERT_EQ(results.size(), 5);
  ASSERT_EQ(results[0], "BEGIN");
  ASSERT_EQ(results[1], "SAVEPOINT");
  ASSERT_STR_CONTAINS(results[2], "injected kAborted");
  ASSERT_EQ(results[3], "aborted");
  ASSERT_EQ(results[4], "aborted");
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 1);
}

// The failed statement's Parse reply reaches the client before its Execute fails: a flush
// request after the Parse sends it. Data sent after BEGIN does not count as sent until the next
// statement starts, so the retry runs. The replay must not send ParseComplete a second time.
TEST_F(PgTransactionReplayTest, FlushedParseReplyNotRepeated) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  auto conn = ASSERT_RESULT(ConnectLibpq());
  ASSERT_OK(Exec(conn, "BEGIN"));

  ASSERT_EQ(PQenterPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());
  ASSERT_EQ(PQsendPrepare(conn.get(), "", "SELECT fail_first_call()", 0, nullptr), 1)
      << PQerrorMessage(conn.get());
  ASSERT_EQ(PQsendFlushRequest(conn.get()), 1) << PQerrorMessage(conn.get());
  ASSERT_EQ(PQflush(conn.get()), 0) << PQerrorMessage(conn.get());
  // ParseComplete arrived: the server flushed it before it saw the Execute.
  {
    PGResultPtr res(PQgetResult(conn.get()));
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK) << PQresultErrorMessage(res.get());
    ASSERT_EQ(PQgetResult(conn.get()), nullptr);
  }

  ASSERT_EQ(PQsendQueryPrepared(conn.get(), "", 0, nullptr, nullptr, nullptr, 0), 1)
      << PQerrorMessage(conn.get());
  ASSERT_EQ(PQpipelineSync(conn.get()), 1) << PQerrorMessage(conn.get());
  const auto results = ASSERT_RESULT(ResultsUntilSync(conn));
  ASSERT_EQ(PQexitPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());
  ASSERT_OK(Exec(conn, "COMMIT"));

  ASSERT_EQ(results, std::vector<std::string>{"1"});
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 2);
}

// Messages that never ran are not copied. After an error in a transaction block, the block
// rejects every statement until ROLLBACK. A replay of the next transaction must not run the
// rejected INSERT, which would then commit.
TEST_F(PgTransactionReplayTest, RejectedStatementNotReplayed) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_NOK_STR_CONTAINS(conn.Execute("SELECT 1 / 0"), "division by zero");
  ASSERT_NOK_STR_CONTAINS(conn.Execute("INSERT INTO t VALUES (1)"),
                          "current transaction is aborted");
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 0);
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// The same for the extended protocol: after an error, the server skips the client's messages up
// to the next Sync. A replay of the next transaction must not run the skipped INSERT.
TEST_F(PgTransactionReplayTest, SkippedPipelineStatementNotReplayed) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t (k INT)"));
  auto conn = ASSERT_RESULT(ConnectLibpq());
  ASSERT_EQ(PQenterPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());
  for (const auto* query : {"SELECT 1 / 0", "INSERT INTO t VALUES (1)"}) {
    ASSERT_EQ(PQsendQueryParams(conn.get(), query, 0, nullptr, nullptr, nullptr, nullptr, 0), 1)
        << PQerrorMessage(conn.get());
  }
  ASSERT_EQ(PQpipelineSync(conn.get()), 1) << PQerrorMessage(conn.get());
  const auto results = ASSERT_RESULT(ResultsUntilSync(conn));
  ASSERT_EQ(results.size(), 2);
  ASSERT_STR_CONTAINS(results[0], "division by zero");
  ASSERT_EQ(results[1], "aborted");
  ASSERT_EQ(PQexitPipelineMode(conn.get()), 1) << PQerrorMessage(conn.get());

  ASSERT_OK(Exec(conn, "BEGIN"));
  {
    PGResultPtr res(PQexec(conn.get(), "SELECT fail_first_call()"));
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res.get());
  }
  ASSERT_OK(Exec(conn, "COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(setup_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 0);
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 2);
}

// A Query message that starts with BEGIN and runs another statement counts as that statement:
// the client already has the INSERT's RETURNING value, so a replay that inserts a new row under
// a new value would contradict it. The later failure is refused.
TEST_F(PgTransactionReplayTest, StatementAfterBeginInOneQueryNotReplayed) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t (k BIGINT)"));
  ASSERT_OK(setup_conn.Execute("CREATE SEQUENCE keys CACHE 1"));
  auto conn = ASSERT_RESULT(ConnectLibpq());
  {
    PGResultPtr res(
        PQexec(conn.get(), "BEGIN; INSERT INTO t VALUES (nextval('keys')) RETURNING k"));
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res.get());
    ASSERT_STREQ(PQgetvalue(res.get(), 0, 0), "1");
  }
  {
    PGResultPtr res(PQexec(conn.get(), "SELECT fail_first_call()"));
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR);
    ASSERT_STR_CONTAINS(PQresultErrorMessage(res.get()),
                        "a statement other than BEGIN ran earlier");
  }
  ASSERT_OK(Exec(conn, "ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(setup_conn.FetchRow<int64_t>("SELECT last_value FROM keys")), 1);
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 1);
}

// The legacy in-place restart still retries.
TEST_F(PgTransactionReplayTest, LegacyRestartRetries) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(conn.Execute("SET yb_enable_legacy_transaction_restart = on"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fail_first_call()")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// statement_timeout bounds all attempts together, as with the in-place restart, which keeps one
// timer for every attempt. Each attempt sleeps for two thirds of the timeout, so one attempt
// finishes within it and two do not. A replay whose messages each started the timer again would
// let the second attempt finish.
TEST_F(PgTransactionReplayTest, StatementTimeoutCoversReplay) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  const auto attempt_s = 2 * kTimeMultiplier;
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE FUNCTION sleep_then_fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS $$$$ "
      "DECLARE attempt bigint := nextval('attempts'); "
      "BEGIN "
      "PERFORM pg_sleep($0); "
      "IF attempt = 1 THEN "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$$$",
      attempt_s));
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = $0", attempt_s * 3 / 2 * 1000));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_NOK_STR_CONTAINS(conn.FetchRow<int32_t>("SELECT sleep_then_fail_first_call()"),
                          "canceling statement due to statement timeout");
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(conn.Execute("RESET statement_timeout"));
  // Precondition: the first attempt failed and the retry started the second one.
  ASSERT_EQ(ASSERT_RESULT(Attempts(conn)), 2);
}

// transaction_timeout, like statement_timeout, bounds all attempts together. Its expiry ends the
// session with a FATAL, which PGConn reports as a closed connection.
TEST_F(PgTransactionReplayTest, TransactionTimeoutCoversReplay) {
  auto conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  const auto attempt_s = 2 * kTimeMultiplier;
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE FUNCTION sleep_then_fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS $$$$ "
      "DECLARE attempt bigint := nextval('attempts'); "
      "BEGIN "
      "PERFORM pg_sleep($0); "
      "IF attempt = 1 THEN "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$$$",
      attempt_s));
  ASSERT_OK(conn.ExecuteFormat("SET transaction_timeout = $0", attempt_s * 3 / 2 * 1000));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_NOK_STR_CONTAINS(conn.FetchRow<int32_t>("SELECT sleep_then_fail_first_call()"),
                          "server closed the connection");
  auto check_conn = ASSERT_RESULT(Connect());
  // Precondition: the first attempt failed and the retry started the second one.
  ASSERT_EQ(ASSERT_RESULT(Attempts(check_conn)), 2);
}

// A replayed autocommit statement in a Query message starts its transaction after the replay's
// phase is back to RECORDING; it must still get the carried state. now() shows the start time:
// the failed attempt saves it in a sequence, which the abort does not roll back.
TEST_F(PgTransactionReplayTest, AutocommitQueryKeepsStartTime) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(setup_conn.Execute("CREATE SEQUENCE first_now"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE FUNCTION now_then_fail_first_call() RETURNS bigint LANGUAGE plpgsql STABLE AS $$ "
      "DECLARE t bigint := (extract(epoch FROM now()) * 1000000)::bigint; "
      "BEGIN "
      "IF nextval('attempts') = 1 THEN "
      "PERFORM setval('first_now', t); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN t; END $$"));
  auto conn = ASSERT_RESULT(ConnectLibpq());
  PGResultPtr res(PQexec(conn.get(), "SELECT now_then_fail_first_call()"));
  ASSERT_EQ(PQresultStatus(res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res.get());
  ASSERT_EQ(std::stoll(PQgetvalue(res.get(), 0, 0)),
            ASSERT_RESULT(setup_conn.FetchRow<int64_t>("SELECT last_value FROM first_now")));
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 2);
}

// A fast-path function call (libpq's PQfn) is a statement other than BEGIN, so a later failure
// is refused, as after any other statement. A replay would run the call again and send its reply
// to the client again. The sequence fp_calls counts how many times the call runs.
TEST_F(PgTransactionReplayTest, FastPathCallBeforeStatement) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  ASSERT_OK(setup_conn.Execute("CREATE SEQUENCE fp_calls CACHE 1"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE FUNCTION fp_call() RETURNS int LANGUAGE plpgsql VOLATILE AS $$ BEGIN "
      "RETURN nextval('fp_calls'); END $$"));
  const auto fp_call_oid = ASSERT_RESULT(setup_conn.FetchRow<PGOid>(
      "SELECT 'fp_call'::regproc::oid"));

  auto conn = ASSERT_RESULT(ConnectLibpq());
  ASSERT_OK(Exec(conn, "BEGIN"));

  int fp_result = 0;
  int fp_result_len = 0;
  {
    PGResultPtr res(PQfn(conn.get(), fp_call_oid, &fp_result, &fp_result_len,
                         /* result_is_int */ 1, /* args */ nullptr, /* nargs */ 0));
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK) << PQresultErrorMessage(res.get());
  }
  ASSERT_EQ(fp_result, 1);

  // Collect every result the SELECT produces, so an extra reply from the replay shows up.
  ASSERT_EQ(PQsendQuery(conn.get(), "SELECT fail_first_call()"), 1) << PQerrorMessage(conn.get());
  std::vector<std::string> results;
  while (PGResultPtr res{PQgetResult(conn.get())}) {
    const auto status = PQresultStatus(res.get());
    results.push_back(
        status == PGRES_TUPLES_OK ? std::string(PQgetvalue(res.get(), 0, 0))
                                  : Format("$0: $1", PQresStatus(status),
                                           PQresultErrorMessage(res.get())));
  }
  ASSERT_OK(Exec(conn, "ROLLBACK"));

  ASSERT_EQ(results.size(), 1);
  ASSERT_STR_CONTAINS(results[0], "injected kAborted");
  ASSERT_STR_CONTAINS(results[0], "a statement other than BEGIN ran earlier");
  ASSERT_EQ(ASSERT_RESULT(setup_conn.FetchRow<int64_t>("SELECT last_value FROM fp_calls")), 1);
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 1);
}

// With wait queues off, a retry after a conflict or abort first sleeps for a backoff. A cancel
// that arrives during that sleep must end the statement: the main loop's error handler and the
// replay must not drop it. Another session waits until the backend reports the backoff wait
// event, then cancels it.
class PgTransactionReplayBackoffTest : public PgTransactionReplayTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_wait_queues) = false;
    PgTransactionReplayTest::SetUp();
  }
};

TEST_F(PgTransactionReplayBackoffTest, CancelDuringBackoffNotLost) {
  auto setup_conn = ASSERT_RESULT(ConnectWithFailFirstCall());
  auto conn = ASSERT_RESULT(ConnectLibpq());
  // The first backoff is retry_min_backoff, so the sleep lasts until the cancel cuts it short.
  ASSERT_OK(Exec(conn, "SET retry_min_backoff = 600000"));
  ASSERT_OK(Exec(conn, "SET retry_max_backoff = 600001"));
  const auto pid = PQbackendPID(conn.get());
  ASSERT_EQ(PQsendQuery(conn.get(), "SELECT fail_first_call()"), 1) << PQerrorMessage(conn.get());

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(setup_conn.FetchRow<int64_t>(Format(
            "SELECT COUNT(*) FROM pg_stat_activity WHERE pid = $0 "
            "AND wait_event = 'YBTxnConflictBackoff'", pid))) == 1;
      },
      30s * kTimeMultiplier, "backend sleeps in the retry backoff"));
  ASSERT_TRUE(ASSERT_RESULT(setup_conn.FetchRow<bool>(
      Format("SELECT pg_cancel_backend($0)", pid))));

  PGResultPtr res(PQgetResult(conn.get()));
  ASSERT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR) << PQgetvalue(res.get(), 0, 0);
  ASSERT_STR_CONTAINS(PQresultErrorMessage(res.get()), "canceling statement due to user request");
  // The replay did not run the statement again.
  ASSERT_EQ(ASSERT_RESULT(Attempts(setup_conn)), 1);
}

} // namespace yb::pgwrapper
