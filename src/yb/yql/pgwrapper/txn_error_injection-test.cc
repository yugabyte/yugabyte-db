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

// The whole-transaction retry aborts the failed attempt and replays only BEGIN. In a pipeline, a
// SET before the failing statement has not sent its reply yet, so the output checks let the retry
// through, but the abort would undo the SET and the retry would run without it. So in REPEATABLE
// READ the retry must be refused once a statement other than BEGIN has run in the transaction, and
// allowed when only BEGIN has.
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

  static constexpr auto kRefusal = "a statement other than BEGIN already ran in the transaction";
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

} // namespace yb::pgwrapper
