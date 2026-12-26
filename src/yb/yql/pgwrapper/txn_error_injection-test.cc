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

#include "yb/util/flags.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_double(TEST_inject_read_restart_with_probability);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks);
DECLARE_int32(ysql_sequence_cache_minval);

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

// The whole-transaction retry aborts the failed attempt and rebuilds only BEGIN. In a pipeline, a
// SET before the failing statement has not sent its reply yet, so the output checks let the retry
// through, but the abort would undo the SET and the retry would run without it. So the retry must
// be refused once a SET has run in the transaction, and allowed when only BEGIN has.
TEST_F(PgInjectReadRestartTest, PipelinedRetryRefusedAfterSet) {
  ASSERT_RESULT(SetUpKeysTable());
  const auto conn_str = Format(
      "host=$0 port=$1 user=$2", pg_host_port().host(), pg_host_port().port(),
      PGConnSettings::kDefaultUser);
  PGConnPtr conn(PQconnectdb(conn_str.c_str()));
  ASSERT_EQ(PQstatus(conn.get()), CONNECTION_OK) << PQerrorMessage(conn.get());

  // Returns the first error message the pipeline reports, or an empty string.
  auto run_pipeline = [&conn](const std::vector<std::string>& queries) -> Result<std::string> {
    SCHECK_EQ(PQenterPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    for (const auto& query : queries) {
      SCHECK_EQ(PQsendQueryParams(conn.get(), query.c_str(), 0, nullptr, nullptr, nullptr,
                                  nullptr, 0),
                1, IllegalState, PQerrorMessage(conn.get()));
    }
    SCHECK_EQ(PQpipelineSync(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    std::string error;
    for (;;) {
      PGResultPtr res(PQgetResult(conn.get()));
      if (!res) {
        SCHECK_NE(PQstatus(conn.get()), CONNECTION_BAD, IllegalState, PQerrorMessage(conn.get()));
        continue;
      }
      const auto status = PQresultStatus(res.get());
      if (status == PGRES_PIPELINE_SYNC) {
        break;
      }
      if (status == PGRES_FATAL_ERROR && error.empty()) {
        error = PQresultErrorMessage(res.get());
      }
    }
    SCHECK_EQ(PQexitPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    return error;
  };

  static constexpr auto kRefusal = "a SET ran earlier in the transaction";
  ASSERT_RESULT(run_pipeline({"SET yb_max_query_layer_retries = 2"}));
  ASSERT_OK(SET_FLAG(TEST_inject_read_restart_with_probability, 1.0));

  // Every attempt hits a read restart, so both pipelines fail; only the reason differs.
  auto error = ASSERT_RESULT(run_pipeline({
      "BEGIN ISOLATION LEVEL REPEATABLE READ", kFanOutQuery, "COMMIT"}));
  ASSERT_STR_CONTAINS(error, "Restart read required");
  ASSERT_STR_NOT_CONTAINS(error, kRefusal);
  // The error leaves the transaction block aborted after the Sync.
  ASSERT_EQ(ASSERT_RESULT(run_pipeline({"ROLLBACK"})), "");

  error = ASSERT_RESULT(run_pipeline({
      "BEGIN ISOLATION LEVEL REPEATABLE READ", "SET work_mem = '8MB'", kFanOutQuery, "COMMIT"}));
  ASSERT_STR_CONTAINS(error, kRefusal);
  ASSERT_EQ(ASSERT_RESULT(run_pipeline({"ROLLBACK"})), "");
}

// A whole-transaction retry aborts the transaction and starts a new one, which must have the
// options BEGIN set up. The first statement after BEGIN raises a retryable error (YB001,
// kAborted) on its first call only, counted with a sequence whose cache is 1, and reads the
// three transaction options; the retry must see the ones BEGIN gave, none of them a default.
class PgRetryRestoresBeginTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_minval) = 1;
    PgMiniTestBase::SetUp();
  }
};

TEST_F(PgRetryRestoresBeginTest, IsolationReadOnlyAndDeferrable) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE SEQUENCE first_call CACHE 1"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS $$ BEGIN "
      "IF nextval('first_call') = 1 THEN "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$"));
  ASSERT_OK(conn.Execute("SET yb_max_query_layer_retries = 1"));

  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY DEFERRABLE"));
  auto options = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT fail_first_call() || ' ' || current_setting('transaction_isolation') || ' ' || "
      "current_setting('transaction_read_only') || ' ' || "
      "current_setting('transaction_deferrable')"));
  ASSERT_OK(conn.Execute("COMMIT"));

  // Precondition: the statement failed once and was retried.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT last_value FROM first_call")), 2);
  ASSERT_EQ(options, "1 serializable on on");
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
// sequence's last_value counts the attempts. The statement is prepared before the transaction, so
// the transaction itself creates no prepared statement.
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

// #40927: the same with a partitioned table, as when a partition is dropped while queries scan the
// table. The plan scans all four partitions; the first attempt drops pq_1 and its 10 rows, so the
// retry must count the other 30.
TEST_F(PgRetryAfterConcurrentDdlTest, DropPartitionBetweenAttempts) {
  auto conn = ASSERT_RESULT(Connect());
  const auto dblink_conn_str = Format(
      "host=$0 port=$1 user=$2 dbname=yugabyte", pg_host_port().host(), pg_host_port().port(),
      PGConnSettings::kDefaultUser);
  ASSERT_OK(conn.Execute("CREATE EXTENSION dblink"));
  ASSERT_OK(conn.Execute("CREATE TABLE pq (id INT, v INT) PARTITION BY RANGE (id)"));
  for (int i = 0; i < 4; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE pq_$0 PARTITION OF pq FOR VALUES FROM ($1) TO ($2)", i, i * 1000,
        (i + 1) * 1000));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO pq SELECT g, g FROM generate_series($0, $1) g", i * 1000, i * 1000 + 9));
  }
  ASSERT_OK(conn.Execute("CREATE SEQUENCE first_call CACHE 1"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE FUNCTION drop_partition_then_fail_first_call() RETURNS int LANGUAGE plpgsql STABLE "
      "AS $$$$ BEGIN "
      "IF nextval('first_call') = 1 THEN "
      "PERFORM dblink_exec('$0', 'DROP TABLE pq_1'); "
      "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
      "END IF; "
      "RETURN 1; END $$$$",
      dblink_conn_str));
  ASSERT_OK(conn.Execute("SET yb_max_query_layer_retries = 1"));

  // Precondition: the plan scans pq_1, and the function is a one-time filter.
  auto plan = ASSERT_RESULT(conn.FetchAllAsString(
      "EXPLAIN (COSTS OFF) "
      "SELECT count(*) FROM pq WHERE drop_partition_then_fail_first_call() = 1"));
  ASSERT_STR_CONTAINS(plan, "pq_1");
  ASSERT_STR_CONTAINS(plan, "One-Time Filter");

  ASSERT_OK(conn.Prepare(
      "q", "SELECT count(*) FROM pq WHERE drop_partition_then_fail_first_call() = 1"));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  auto result = conn.FetchPrepared("q");

  // Precondition: both attempts ran, and pq_1 was gone before the second one.
  auto check_conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(check_conn.FetchRow<int64_t>("SELECT last_value FROM first_call")), 2);
  ASSERT_EQ(ASSERT_RESULT(check_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM pg_class WHERE relname = 'pq_1'")), 0);

  ASSERT_OK(result);
  ASSERT_EQ(ASSERT_RESULT(GetValue<int64_t>(result->get(), 0, 0)), 30);
  ASSERT_OK(conn.Execute("COMMIT"));
}

} // namespace yb::pgwrapper
