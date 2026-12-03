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

#include "yb/integration-tests/upgrade-tests/upgrade_test_base.h"

#include "yb/util/backoff_waiter.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb {

// ysql_yb_enable_command_id_infra makes writes record their command id in intents and reads
// filter their transaction's own intents by it.  Until it is promoted, the cluster must behave as
// the old version does, so that rolling back is safe; once promoted, a transaction that wrote
// intents without command ids must still see them.
class CommandIdUpgradeTest : public UpgradeTestBase {
 public:
  CommandIdUpgradeTest() : UpgradeTestBase(kBuild_2025_1_1_0) {}

 protected:
  Result<pgwrapper::PGConn> Connect() { return cluster_->ConnectToDB(); }

  // A cursor's later FETCH reads the rows its transaction wrote after DECLARE without command
  // ids (the in_txn_limit is picked at the first FETCH), and does not read them with command ids
  // (the cursor's snapshot is taken at DECLARE), as in PostgreSQL.
  Status CheckCursorVisibility(pgwrapper::PGConn& conn, bool command_ids) {
    const auto before = VERIFY_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t"));
    RETURN_NOT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn.Execute("DECLARE c CURSOR FOR SELECT count(*) FROM t"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO t VALUES (100000, 0)"));
    const auto seen = VERIFY_RESULT(conn.FetchRow<int64_t>("FETCH ALL FROM c"));
    RETURN_NOT_OK(conn.RollbackTransaction());
    SCHECK_EQ(seen, command_ids ? before : before + 1, IllegalState, "Unexpected cursor count");
    return Status::OK();
  }

  // A statement sees its transaction's earlier statements' writes but not its own.
  Status CheckOwnWrites(pgwrapper::PGConn& conn) {
    const auto before = VERIFY_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t"));
    RETURN_NOT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn.Execute("INSERT INTO t SELECT k + 1000000, v FROM t"));
    const auto updated = VERIFY_RESULT(conn.FetchRow<int64_t>(
        "WITH u AS (UPDATE t SET v = v + 1 WHERE k > 1000000 RETURNING 1) "
        "SELECT count(*) FROM u"));
    const auto after = VERIFY_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t"));
    RETURN_NOT_OK(conn.RollbackTransaction());
    SCHECK_EQ(after, 2 * before, IllegalState, "Unexpected row count");
    SCHECK_EQ(updated, before, IllegalState, "Unexpected updated row count");
    return Status::OK();
  }

  Status CheckGuc(pgwrapper::PGConn& conn, bool expected) {
    const auto value = VERIFY_RESULT(conn.FetchRow<std::string>(
        "SHOW yb_enable_command_id_infra"));
    SCHECK_EQ(value, expected ? "on" : "off", IllegalState, "Unexpected GUC value");
    return Status::OK();
  }
};

TEST_F(CommandIdUpgradeTest, OwnWritesAcrossUpgradeAndRollback) {
  ASSERT_OK(StartClusterInOldVersion());
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 10) i"));
    ASSERT_OK(CheckOwnWrites(conn));
    ASSERT_OK(CheckCursorVisibility(conn, /*command_ids=*/false));
  }

  // Until the AutoFlag is promoted, no intent records a command id and no read sends one.
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(CheckGuc(conn, false));
    ASSERT_OK(CheckOwnWrites(conn));
    ASSERT_OK(CheckCursorVisibility(conn, /*command_ids=*/false));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (11, 11)"));
  }

  ASSERT_OK(RollbackClusterToOldVersion());
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 11);
    ASSERT_OK(CheckOwnWrites(conn));
  }

  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));

  // A transaction that writes intents without command ids and then reads with them after the
  // promotion falls back to the in_txn_limit for those intents.
  auto span_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(span_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(span_conn.Execute("INSERT INTO t VALUES (12, 12)"));

  ASSERT_OK(FinalizeUpgrade());

  ASSERT_OK(WaitFor([&span_conn]() -> Result<bool> {
    return VERIFY_RESULT(span_conn.FetchRow<std::string>("SHOW yb_enable_command_id_infra")) ==
           "on";
  }, 60s, "Wait for the promoted GUC to reach the backend"));
  ASSERT_EQ(ASSERT_RESULT(span_conn.FetchRow<int64_t>("SELECT count(*) FROM t WHERE k = 12")), 1);
  ASSERT_OK(span_conn.Execute("INSERT INTO t SELECT k + 20000, v FROM t"));
  ASSERT_EQ(ASSERT_RESULT(span_conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 24);
  ASSERT_OK(span_conn.CommitTransaction());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(CheckGuc(conn, true));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 24);
  ASSERT_OK(CheckOwnWrites(conn));
  ASSERT_OK(CheckCursorVisibility(conn, /*command_ids=*/true));
}

}  // namespace yb
