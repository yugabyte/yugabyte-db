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

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/ql_value.h"
#include "yb/gutil/integral_types.h"

#include "yb/client/session.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_op.h"

#include "yb/common/entity_ids.h"
#include "yb/common/ql_protocol_util.h"
#include "yb/common/jsonb.h"
#include "yb/common/schema.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master_defaults.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/stateful_services/stateful_service_base.h"
#include "yb/tserver/stateful_services/pg_auto_analyze_service.h"
#include "yb/tserver/stateful_services/pg_auto_analyze_table.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/pg_util.h"
#include "yb/util/string_case.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tostring.h"

#include "yb/yql/cql/ql/util/statement_result.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_auto_analyze_infra);
DECLARE_uint64(ysql_node_level_mutation_reporting_interval_ms);
DECLARE_uint32(ysql_cluster_level_mutation_persist_interval_ms);
DECLARE_uint32(ysql_auto_analyze_threshold);
DECLARE_double(ysql_auto_analyze_scale_factor);
DECLARE_uint32(ysql_auto_analyze_batch_size);
DECLARE_uint32(ysql_auto_analyze_max_cooldown_per_table);
DECLARE_uint32(ysql_auto_analyze_min_cooldown_per_table);
DECLARE_double(ysql_auto_analyze_cooldown_per_table_scale_factor);
DECLARE_bool(TEST_sort_auto_analyze_target_table_ids);
DECLARE_int32(TEST_simulate_analyze_deleted_table_secs);
DECLARE_string(vmodule);
DECLARE_int64(TEST_delay_after_table_analyze_ms);
DECLARE_bool(ysql_yb_user_ddls_preempt_auto_analyze);
DECLARE_uint64(TEST_ysql_auto_analyze_max_history_entries);
DECLARE_int32(ysql_auto_analyze_max_retry_backoff);

using namespace std::chrono_literals;

namespace yb {

std::string GetStatefulServiceTableName(const StatefulServiceKind& service_kind) {
  return ToLowerCase(StatefulServiceKind_Name(service_kind)) + "_table";
}

const client::YBTableName kAutoAnalyzeFullyQualifiedTableName(
    YQL_DATABASE_CQL, master::kSystemNamespaceName,
    GetStatefulServiceTableName(StatefulServiceKind::PG_AUTO_ANALYZE));

namespace pgwrapper {
namespace {

class PgAutoAnalyzeTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = true;

    // Set low values for the node level mutation reporting and the cluster level persisting
    // intervals. This ensures that the aggregate mutations are frequently applied to the underlying
    // YCQL table, hence capping the test time low.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_node_level_mutation_reporting_interval_ms) = 10;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cluster_level_mutation_persist_interval_ms) = 10;
    google::SetVLOGLevel("pg_auto_analyze_service", 2);
    // To ensure that auto-analyze doesn't preempt other DDLs.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_user_ddls_preempt_auto_analyze) = true;

    PgMiniTestBase::SetUp();

    ASSERT_OK(CreateClient());
    ASSERT_OK(client_->WaitForCreateTableToFinish(kAutoAnalyzeFullyQualifiedTableName));
  }

  void DoTearDown() override {
    // Stop auto-analyze and wait for it to become fully idle before tearing PostgreSQL down. These
    // tests can drive ANALYZE almost continuously, so an internal auto-analyze connection may be
    // mid-cycle when PgSupervisor issues fast shutdown; aborting that in-flight distributed
    // transaction during shutdown can keep a backend busy long enough (especially under ASAN) to
    // exceed the fixed 60s graceful-exit deadline, aborting the test. After disabling the service,
    // at most one already-started cycle can still run. It is not enough to wait only for ANALYZE
    // statements: between its statements the service backend is momentarily "idle in transaction"
    // while still holding an open distributed transaction, which is exactly the state that stalls
    // fast shutdown. So wait until no other client backend is active or holding a transaction for a
    // continuous settle window.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    // Best effort: if the test already failed or the cluster is down we cannot connect, so just
    // proceed with teardown.
    auto conn = Connect();
    if (conn.ok()) {
      const int64_t settle_ms = 3000 * kTimeMultiplier;
      auto last_active = MonoTime::Now();
      auto status = WaitFor([&]() -> Result<bool> {
        auto count = conn->FetchRow<pgwrapper::PGUint64>(
            "SELECT count(*) FROM pg_stat_activity WHERE pid <> pg_backend_pid() "
            "AND backend_type = 'client backend' AND state <> 'idle'");
        if (!count.ok() || *count != 0) {
          last_active = MonoTime::Now();
          return false;
        }
        return (MonoTime::Now() - last_active).ToMilliseconds() >= settle_ms;
      }, 90s * kTimeMultiplier, "Wait for auto-analyze to become idle");
      LOG_IF(WARNING, !status.ok())
          << "Auto-analyze did not become idle before teardown: " << status;
    } else {
      LOG(WARNING) << "Skipping auto-analyze drain, cannot connect: " << conn.status();
    }

    PgMiniTestBase::DoTearDown();
  }

  // TODO(#26103): Change this to 3 to test cross tablet server mutation aggregation.
  size_t NumTabletServers() override {
    return 1;
  }

  void GetTableMutationsFromCQLTable(std::unordered_map<TableId, uint64>* table_mutations) {
    client::TableHandle table;
    CHECK_OK(table.Open(kAutoAnalyzeFullyQualifiedTableName, client_.get()));

    auto session = NewSession();
    const client::YBqlReadOpPtr op = table.NewReadOp(session->arena());
    auto* const req = op->mutable_request();
    table.AddColumns(
        {yb::master::kPgAutoAnalyzeTableId, yb::master::kPgAutoAnalyzeMutations}, req);

    CHECK_OK(session->TEST_ApplyAndFlush(op));
    EXPECT_EQ(op->response().status(), QLResponsePB::YQL_STATUS_OK);
    auto rowblock = ql::RowsResult(op.get()).GetRowBlock();
    for (const auto& row : rowblock->rows()) {
      (*table_mutations)[row.column(0).string_value()] = row.column(1).int64_value();
    }
  }

  Status SetTableMutationCountInCQLTable(const TableId& table_id, int64_t mutations) {
    client::TableHandle table;
    RETURN_NOT_OK(table.Open(kAutoAnalyzeFullyQualifiedTableName, client_.get()));

    auto session = NewSession();
    std::vector<client::YBOperationPtr> ops;
    ops.reserve(2);

    const auto update_op = table.NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_UPDATE);
    auto* const update_req = update_op->mutable_request();
    QLAddStringHashValue(update_req, table_id);
    table.AddInt64ColumnValue(update_req, master::kPgAutoAnalyzeMutations, mutations);
    update_req->mutable_if_expr()->mutable_condition()->set_op(QL_OP_EXISTS);
    ops.push_back(update_op);

    const auto insert_op = table.NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_INSERT);
    auto* const insert_req = insert_op->mutable_request();
    QLAddStringHashValue(insert_req, table_id);
    table.AddInt64ColumnValue(insert_req, master::kPgAutoAnalyzeMutations, mutations);
    insert_req->mutable_if_expr()->mutable_condition()->set_op(QL_OP_NOT_EXISTS);
    ops.push_back(insert_op);

    return session->TEST_ApplyAndFlush(ops);
  }

  Result<stateful_service::AutoAnalyzeInfoMap> GetAutoAnalyzeInfoFromCQLTable() {
    client::TableHandle table;
    CHECK_OK(table.Open(kAutoAnalyzeFullyQualifiedTableName, client_.get()));

    auto session = NewSession();
    const client::YBqlReadOpPtr op = table.NewReadOp(session->arena());
    auto* const req = op->mutable_request();
    table.AddColumns(
        {yb::master::kPgAutoAnalyzeTableId, yb::master::kPgAutoAnalyzeMutations,
         yb::master::kPgAutoAnalyzeLastAnalyzeInfo}, req);
    CHECK_OK(session->TEST_ApplyAndFlush(op));
    SCHECK_EQ(op->response().status(), QLResponsePB::YQL_STATUS_OK, IllegalState,
              "Failed to get auto analyze info from CQL table");

    auto rowblock = ql::RowsResult(op.get()).GetRowBlock();
    auto& row_schema = rowblock->schema();
    auto table_id_idx = row_schema.find_column(master::kPgAutoAnalyzeTableId);
    auto mutations_idx = row_schema.find_column(master::kPgAutoAnalyzeMutations);
    auto analyze_history_idx = row_schema.find_column(master::kPgAutoAnalyzeLastAnalyzeInfo);

    stateful_service::AutoAnalyzeInfoMap table_id_to_info_maps;

    for (const auto& row : rowblock->rows()) {
      TableId table_id = row.column(table_id_idx).string_value();
      int64_t mutations = row.column(mutations_idx).int64_value();
      stateful_service::AutoAnalyzeInfo info(mutations);

      info.analyze_history =
          VERIFY_RESULT(stateful_service::PgAutoAnalyzeService::ParseHistoryFromJsonb(
              row.column(analyze_history_idx).value()));

      table_id_to_info_maps[table_id] = std::move(info);
    }

    return table_id_to_info_maps;
  }

  Status ExecuteStmtAndCheckMutationCounts(
      const std::function<void()>& stmt_executor,
      const std::unordered_map<TableId, uint64>& expected_table_mutations) {
    std::unordered_map<TableId, uint64> table_mutations_in_cql_table_before;
    GetTableMutationsFromCQLTable(&table_mutations_in_cql_table_before);
    stmt_executor();

    // Sleep for ysql_node_level_mutation_reporting_interval_ms and
    // ysql_cluster_level_mutation_persist_interval_ms plus some buffer to ensure
    // that the mutation counts have been reported to and applied by the global auto-analyze
    // service.
    auto wait_for_mutation_reporting_and_persisting_ms =
        FLAGS_ysql_node_level_mutation_reporting_interval_ms +
        FLAGS_ysql_cluster_level_mutation_persist_interval_ms + 50 * kTimeMultiplier;
    std::this_thread::sleep_for(wait_for_mutation_reporting_and_persisting_ms * 1ms);

    std::unordered_set<TableId> reached;
    RETURN_NOT_OK(WaitFor([this, &table_mutations_in_cql_table_before, &reached,
                           &expected_table_mutations]() -> Result<bool> {
      std::unordered_map<TableId, uint64> table_mutations_in_cql_table_after;
      GetTableMutationsFromCQLTable(&table_mutations_in_cql_table_after);
      for (const auto& [table_id, expected_mutations] : expected_table_mutations) {
        if (reached.contains(table_id)) {
          continue;
        }
        auto before = table_mutations_in_cql_table_before[table_id];
        auto after = table_mutations_in_cql_table_after[table_id];
        LOG(INFO)
            << table_id << ") before: " << before << ", after: " << after << ", expected: "
            << expected_mutations;
        if (after - before == expected_mutations) {
          reached.insert(table_id);
        }
      }
      return reached.size() == expected_table_mutations.size();
    }, 10s * kTimeMultiplier, "Check mutations count"));

    return Status::OK();
  }

  Status WaitForTableReltuples(PGConn& conn, const std::string& table_name,
        int expected_reltuples,
        bool ensure_analyze_not_triggered = false) {
    LOG(INFO) << "Waiting for table " << table_name << " to have " << expected_reltuples
              << " reltuples (ensure_analyze_not_triggered: "
              << ensure_analyze_not_triggered << ")";

    // Track the maximum time taken across different WaitForTableReltuples calls to reach
    // the desired expected_reltuples.
    static MonoDelta max_time_to_analyze_finish;

    auto start_time = MonoTime::Now();
    MonoDelta delay = MonoDelta::FromMilliseconds(
        FLAGS_ysql_node_level_mutation_reporting_interval_ms +
        FLAGS_ysql_cluster_level_mutation_persist_interval_ms);

    if (ensure_analyze_not_triggered) {
      // Delay for a good amount of time to ensure analyze wasn't triggered.
      if (max_time_to_analyze_finish)
        delay = max_time_to_analyze_finish;
      delay *= 5 * kTimeMultiplier;
      LOG(INFO) << "Delaying for " << delay.ToMilliseconds() << "ms to ensure analyze wasn't "
          << "triggered. max_time_to_analyze_finish: "
          << max_time_to_analyze_finish.ToMilliseconds() << "ms.";
    }

    SleepFor(delay);

    RETURN_NOT_OK(WaitFor([&conn, &table_name, expected_reltuples]() -> Result<bool> {
      const std::string format_query = "SELECT reltuples FROM pg_class WHERE relname = '$0'";
      auto res = VERIFY_RESULT(conn.FetchFormat(format_query, table_name));
      auto tuples = VERIFY_RESULT(GetValue<float>(res.get(), 0, 0));
      LOG(INFO) << "Saw " << tuples << " reltuples";
      return expected_reltuples == tuples;
    }, 70s * kTimeMultiplier, "Check expected reltuples vs actual reltuples",
    delay));

    if (!ensure_analyze_not_triggered) {
      auto duration = MonoTime::Now() - start_time;
      max_time_to_analyze_finish =
          (max_time_to_analyze_finish && max_time_to_analyze_finish > duration) ?
          max_time_to_analyze_finish : duration;
    }

    return Status::OK();
  }

  Result<TableId> GetTableId(const std::string& table_name, const std::string& dbname = "") {
    auto tables = VERIFY_RESULT(client_->ListTables(table_name /* filter */,
                                                    false /* exclude_ysql */,
                                                    dbname /* ysql_db_filter */));
    int count = 0;
    TableId table_id;
    for (auto& table : tables) {
      if (table.table_name() == table_name) {
        ++count;
        table_id = table.table_id();
      }
    }
    SCHECK_EQ(1, count, IllegalState, "Expected exactly one table");
    return table_id;
  }

  Status WaitForTableMutationsCleanUp(std::vector<TableId> ids) {
    RETURN_NOT_OK(WaitFor([this, &ids]() -> Result<bool> {
      std::unordered_map<TableId, uint64> table_mutations_in_cql_table;
      GetTableMutationsFromCQLTable(&table_mutations_in_cql_table);
      for (auto& id : ids) {
        if (table_mutations_in_cql_table.contains(id))
          return false;
      }
      return true;
    }, 120s * kTimeMultiplier, "Check mutations count of deleted tables"));

    return Status::OK();
  }

  Status WaitForTableMutationCount(const TableId& table_id, uint64 expected_mutations) {
    // Mutations are persisted only between service passes, and a pass can take tens of seconds.
    RETURN_NOT_OK(WaitFor([this, &table_id, expected_mutations]() -> Result<bool> {
      std::unordered_map<TableId, uint64> table_mutations_in_cql_table;
      GetTableMutationsFromCQLTable(&table_mutations_in_cql_table);
      const auto it = table_mutations_in_cql_table.find(table_id);
      if (it == table_mutations_in_cql_table.end()) {
        return expected_mutations == 0;
      }
      LOG(INFO) << table_id << " mutations: " << it->second
                << ", expected: " << expected_mutations;
      return it->second == expected_mutations;
    }, 70s * kTimeMultiplier, "Check expected mutations count"));

    return Status::OK();
  }

  // Checks that the service evaluates the table with the given mutation count and does not analyze
  // it. The table must not be in its cooldown, which would hold ANALYZE back regardless.
  Status EnsureAnalyzeNotTriggered(
      PGConn& conn, const std::string& table_name, int expected_reltuples, uint64 mutations) {
    const auto table_id = VERIFY_RESULT(GetTableId(table_name));
    RETURN_NOT_OK(WaitForTableMutationCount(table_id, mutations));
    // One serial task persists mutations and then runs ANALYZE, so passes that log this from now on
    // have read the count above. The line comes after ANALYZE but before the analyzed mutations are
    // subtracted, so the third one means that two such passes have finished their subtraction.
    for (int pass = 0; pass != 3; ++pass) {
      RETURN_NOT_OK(StringWaiterLogSink("UpdateTableMutationsAfterAnalyze: tables: ").WaitFor(
          70s * kTimeMultiplier));
    }
    RETURN_NOT_OK(WaitForTableMutationCount(table_id, mutations));
    return WaitForTableReltuples(conn, table_name, expected_reltuples);
  }
};

// Parameterized over (ysql_enable_auto_analyze_infra, ysql_enable_auto_analyze). Manual ANALYZE
// must be a no-op (no warnings) whenever EITHER flag is disabled, so we exercise all three
// "disabled" permutations: both off, infra-only off, and auto-analyze-only off.
class PgAutoAnalyzeDisabledTest : public PgMiniTestBase,
                                  public ::testing::WithParamInterface<std::tuple<bool, bool>> {
 protected:
  void SetUp() override {
    const auto& [enable_infra, enable_auto_analyze] = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = enable_infra;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = enable_auto_analyze;

    PgMiniTestBase::SetUp();
  }
};

INSTANTIATE_TEST_SUITE_P(
    AutoAnalyzeDisabledFlags, PgAutoAnalyzeDisabledTest,
    ::testing::Values(
        std::make_tuple(false, false),    // both disabled
        std::make_tuple(false, true),     // infra disabled, auto-analyze enabled
        std::make_tuple(true, false)));   // infra enabled, auto-analyze disabled

} // namespace

TEST_P(PgAutoAnalyzeDisabledTest, ManualAnalyzeDoesNotWarnWhenAutoAnalyzeDisabled) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE manual_analyze_disabled_test (h1 INT PRIMARY KEY, v1 INT)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO manual_analyze_disabled_test "
      "SELECT s, s FROM generate_series(1, 10) AS s"));

  std::vector<std::string> warnings;
  conn.SetNoticeProcessor(
      [](void* arg, const char* message) {
        static_cast<std::vector<std::string>*>(arg)->emplace_back(message);
      },
      &warnings);

  ASSERT_OK(conn.Execute("ANALYZE manual_analyze_disabled_test"));
  ASSERT_TRUE(warnings.empty()) << AsString(warnings);
}

TEST_F(PgAutoAnalyzeTest, CheckTableMutationsCount) {
  // Set auto analyze threshold to a large number to prevent running ANALYZEs in this test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  std::string table1_name = "accounts";
  std::string table2_name = "depts";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, r1 INT, v1 INT, v2 INT, PRIMARY KEY(h1, r1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table1_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table2_name));

  const auto table1_id = ASSERT_RESULT(GetTableId(table1_name));
  const auto table2_id = ASSERT_RESULT(GetTableId(table2_name));

  // 1. INSERT multiple rows
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0 SELECT s, s, s, s FROM generate_series(1, 100) AS s", table1_name));
      },
      {{table1_id, 100}, {table2_id, 0}}));

  // 2. SELECTs should have no effect. Test for both pure reads and explicit row-locking SELECTs.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_RESULT(conn.FetchFormat("SELECT * FROM $0 WHERE h1 <= 10", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_RESULT(conn.FetchFormat("SELECT * FROM $0 WHERE h1 <= 10 FOR UPDATE", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  // 3. UPDATE multiple rows
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1 = v1+5 WHERE h1 > 50", table1_name));
      },
      {{table1_id, 50}, {table2_id, 0}}));

  // 4. UPDATE multiple cols of 1 row in a single statement
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1=v1+5, v2=v2-5 WHERE h1 = 5", table1_name));
      },
      {{table1_id, 1}, {table2_id, 0}}));

  // 5. DELETE multiple rows
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE h1 <= 10", table1_name));
      },
      {{table1_id, 10}, {table2_id, 0}}));

  // 6. UPDATE/ DELETE on non-existing rows
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1=v1+5 WHERE h1 <= 10", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE h1 <= 10", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  // 7. INSERT and UPDATE which fail

  // Insert duplicate key
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_NOK(conn.ExecuteFormat("INSERT INTO $0 VALUES (11, 11, 11, 11)", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  // Only some rows in this INSERT are duplicate, but they cause the whole statement to fail
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_NOK(conn.ExecuteFormat(
          "INSERT INTO $0 SELECT s, s, s, s FROM generate_series(90, 110) AS s", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_NOK(conn.ExecuteFormat("UPDATE $0 SET v1 = 1/0 WHERE h1=11", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));


  // 8. Transaction block: rolled back savepoints shouldn't be counted

  // Uncommitted entries shouldn't be counted
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1=v1+5 WHERE h1 > 90", table1_name));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("SAVEPOINT a"));
        ASSERT_OK(conn.Execute(
          Format("UPDATE $0 SET v1=v1+5 WHERE h1 = 11", table1_name)));
        ASSERT_OK(conn.ExecuteFormat("ROLLBACK TO a"));

        ASSERT_OK(conn.ExecuteFormat("SAVEPOINT b"));
        ASSERT_OK(conn.Execute(
          Format("UPDATE $0 SET v1=v1+5 WHERE h1 = 12", table1_name)));
        ASSERT_OK(conn.ExecuteFormat("SAVEPOINT c"));
        ASSERT_OK(conn.Execute(
          Format("UPDATE $0 SET v1=v1+5 WHERE h1 = 13", table1_name)));
        ASSERT_OK(conn.ExecuteFormat("SAVEPOINT d"));
        ASSERT_OK(conn.Execute(
          Format("UPDATE $0 SET v1=v1+5 WHERE h1 = 14", table1_name)));
        ASSERT_OK(conn.ExecuteFormat("ROLLBACK TO c"));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  // Only writes that have committed should be counted i.e., those done as part of rolled back
  // savepoints shouldn't be counted.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("COMMIT"));
      },
      {{table1_id, 11}, {table2_id, 0}}));

  // 9. Transaction block: aborted transactions shouldn't be counted
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name] {
        ASSERT_OK(conn.ExecuteFormat("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1=v1+5 WHERE h1 > 90", table1_name));
        ASSERT_OK(conn.ExecuteFormat("ROLLBACK"));
      },
      {{table1_id, 0}, {table2_id, 0}}));

  // 10. Transaction block: test writes to multiple tables
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name, table2_name] {
        ASSERT_OK(conn.ExecuteFormat("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET v1=v1+5 WHERE h1 > 90", table1_name));
        ASSERT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 SELECT s, s, s, s FROM generate_series(1, 5) AS s", table2_name));
        ASSERT_OK(conn.ExecuteFormat("COMMIT"));
      },
      {{table1_id, 10}, {table2_id, 5}}));

  // TODO(auto-analyze, #19475): Test the following scenarios:
  // 1. Pg connections to more than 1 node.
  // 2. Read committed mode: count only once in case of conflict retries
  // 3. Ensure toggling ysql_enable_table_mutation_counter works
  // 4. Ensure retriable errors are handled in the mutation sender and auto analyze stateful
  //    service. This is to ensure we don't under count when possible.
}

TEST_F(PgAutoAnalyzeTest, TriggerAnalyzeSingleTable) {
  // Adjust auto-analyze threshold to a small value so that we can trigger ANALYZE easily.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "test_tbl";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));

  // INSERT multiple rows, and the mutation count is greater than analyze threshold to trigger
  // ANALYZE.
  // The initial value of reltuples for a newly created table is -1 (unknown), and its initial
  // analyze threshold is 1.
  ASSERT_OK(WaitForTableReltuples(conn, table_name, -1));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 100) AS s",
                               table_name));

  ASSERT_OK(WaitForTableReltuples(conn, table_name, 100));

  // After ANALYZE, the reltuples is 100, and the new analyze threshold is 2.
  // INSERT one row and check auto analyze isn't triggered.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (101, 101)", table_name));
  ASSERT_OK(WaitForTableReltuples(
      conn, table_name, 100, true /* ensure_analyze_not_triggered */));

  // INSERT one more row to trigger analyze.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (102, 102)", table_name));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 102));
}

TEST_F(PgAutoAnalyzeTest, TriggerAnalyzeQuotedIdentifiers) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());

  const std::string schema_name = "s\"chema";
  const std::string table_name = "t\"bl";
  const auto qualified_table_name =
      PqEscapeIdentifier(schema_name) + "." + PqEscapeIdentifier(table_name);

  ASSERT_OK(conn.ExecuteFormat("CREATE SCHEMA $0", PqEscapeIdentifier(schema_name)));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (i INT)", qualified_table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 10)",
                               qualified_table_name));

  ASSERT_OK(WaitForTableReltuples(conn, table_name, 10));
}

TEST_F(PgAutoAnalyzeTest, MutationCountHelperResetAndSaturatingSubtract) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  auto conn = ASSERT_RESULT(Connect());
  constexpr auto kTableName = "mutation_count_helper_test";
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (h1 INT PRIMARY KEY, v1 INT)", kTableName));
  const auto table_id = ASSERT_RESULT(GetTableId(kTableName));

  client::TableHandle table;
  ASSERT_OK(table.Open(kAutoAnalyzeFullyQualifiedTableName, client_.get()));

  ASSERT_OK(SetTableMutationCountInCQLTable(table_id, 15));
  stateful_service::PgAutoAnalyzeMutationSnapshot snapshot{
      .table_id = table_id,
      .mutations = 10,
  };
  auto session = NewSession();
  ASSERT_OK(stateful_service::SubtractPgAutoAnalyzeMutationCounts(
      table, *session, std::span(&snapshot, 1)));
  ASSERT_OK(WaitForTableMutationCount(table_id, 5));

  ASSERT_OK(SetTableMutationCountInCQLTable(table_id, 5));
  snapshot.mutations = 10;
  session = NewSession();
  ASSERT_OK(stateful_service::SubtractPgAutoAnalyzeMutationCounts(
      table, *session, std::span(&snapshot, 1)));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));

  ASSERT_OK(SetTableMutationCountInCQLTable(table_id, 7));
  session = NewSession();
  ASSERT_OK(stateful_service::ResetPgAutoAnalyzeMutationCounts(
      table, *session, std::span(&table_id, 1)));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));
}

TEST_F(PgAutoAnalyzeTest, ManualAnalyzeResetsMutationCount) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  constexpr auto kTableName = "manual_analyze_test";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT PRIMARY KEY, v1 INT)", kTableName));
  const auto table_id = ASSERT_RESULT(GetTableId(kTableName));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO manual_analyze_test "
            "SELECT s, s FROM generate_series(1, 10) AS s"));
      },
      {{table_id, 10}}));

  ASSERT_OK(conn.Execute("ANALYZE manual_analyze_test"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));

  auto wait_for_mutation_reporting_and_persisting_ms =
      FLAGS_ysql_node_level_mutation_reporting_interval_ms +
      FLAGS_ysql_cluster_level_mutation_persist_interval_ms + 50 * kTimeMultiplier;
  std::this_thread::sleep_for(wait_for_mutation_reporting_and_persisting_ms * 1ms);
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO manual_analyze_test "
            "SELECT s, s FROM generate_series(11, 15) AS s"));
      },
      {{table_id, 5}}));
  ASSERT_OK(conn.Execute("ANALYZE manual_analyze_test(v1)"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 5));

  ASSERT_OK(conn.Execute("VACUUM ANALYZE manual_analyze_test"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO manual_analyze_test "
            "SELECT s, s FROM generate_series(16, 20) AS s"));
      },
      {{table_id, 5}}));
  ASSERT_OK(conn.Execute("VACUUM ANALYZE manual_analyze_test(v1)"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 5));
}

TEST_F(PgAutoAnalyzeTest, InternalAnalyzeDoesNotResetMutationCount) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  constexpr auto kTableName = "internal_analyze_test";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT PRIMARY KEY, v1 INT)", kTableName));
  const auto table_id = ASSERT_RESULT(GetTableId(kTableName));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO internal_analyze_test "
            "SELECT s, s FROM generate_series(1, 10) AS s"));
      },
      {{table_id, 10}}));

  ASSERT_OK(conn.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
  ASSERT_OK(conn.Execute("ANALYZE internal_analyze_test"));
  ASSERT_OK(conn.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 10));

  ASSERT_OK(conn.Execute("ANALYZE internal_analyze_test"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));
}

TEST_F(PgAutoAnalyzeTest, ManualAnalyzeDoesNotResetMutationCountWhenTestGucSet) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  constexpr auto kTableName = "manual_analyze_test_guc";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT PRIMARY KEY, v1 INT)", kTableName));
  const auto table_id = ASSERT_RESULT(GetTableId(kTableName));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO manual_analyze_test_guc "
            "SELECT s, s FROM generate_series(1, 10) AS s"));
      },
      {{table_id, 10}}));

  // With the test GUC set, a manual ANALYZE must not reset the mutation count.
  ASSERT_OK(conn.Execute("SET yb_test_analyze_dont_reset_mutations=true"));
  ASSERT_OK(conn.Execute("ANALYZE manual_analyze_test_guc"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 10));

  // Once the GUC is cleared, a manual ANALYZE resets the mutation count again.
  ASSERT_OK(conn.Execute("SET yb_test_analyze_dont_reset_mutations=false"));
  ASSERT_OK(conn.Execute("ANALYZE manual_analyze_test_guc"));
  ASSERT_OK(WaitForTableMutationCount(table_id, 0));
}

TEST_F(PgAutoAnalyzeTest, ManualAnalyzePartitionedTableResetsPartitionMutationCounts) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE partitioned_analyze_test (h1 INT, v1 INT) PARTITION BY RANGE (h1)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE partitioned_analyze_test_p1 "
      "PARTITION OF partitioned_analyze_test FOR VALUES FROM (0) TO (10)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE partitioned_analyze_test_p2 "
      "PARTITION OF partitioned_analyze_test FOR VALUES FROM (10) TO (20)"));

  const auto partition1_id = ASSERT_RESULT(GetTableId("partitioned_analyze_test_p1"));
  const auto partition2_id = ASSERT_RESULT(GetTableId("partitioned_analyze_test_p2"));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute(
            "INSERT INTO partitioned_analyze_test_p1 "
            "SELECT s, s FROM generate_series(1, 5) AS s"));
        ASSERT_OK(conn.Execute(
            "INSERT INTO partitioned_analyze_test_p2 "
            "SELECT s, s FROM generate_series(11, 15) AS s"));
      },
      {{partition1_id, 5}, {partition2_id, 5}}));

  ASSERT_OK(conn.Execute("ANALYZE partitioned_analyze_test"));
  ASSERT_OK(WaitForTableMutationCount(partition1_id, 0));
  ASSERT_OK(WaitForTableMutationCount(partition2_id, 0));
}

TEST_F(PgAutoAnalyzeTest, TriggerAnalyzeMultiTablesMultiDBs) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.1;
  // Without a cooldown, only the threshold decides whether ANALYZE is triggered.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = 0;
  // Create two tables in yugabyte database and one table in db2 database.
  const std::string db2 = "db2";
  const std::string table1_name = "test_tbl";
  const std::string table2_name = "test_tbl2";
  const std::string table3_name = "test_tbl3";
  auto conn = ASSERT_RESULT(Connect());
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table1_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table2_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db2));
  auto conn2 = ASSERT_RESULT(ConnectToDB(db2));
  ASSERT_OK(conn2.ExecuteFormat(table_creation_stmt, table3_name));

  // The initial analyze threshold for all three tables are 10.
  // INSERT multiple rows, and the mutation counts of all three tables are less than
  // their analyze thresholds.
  ASSERT_OK(WaitForTableReltuples(conn, table1_name, -1));
  ASSERT_OK(WaitForTableReltuples(conn, table2_name, -1));
  ASSERT_OK(WaitForTableReltuples(conn2, table3_name, -1));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 9) AS s",
                               table1_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 9) AS s",
                               table2_name));
  ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 9) AS s",
                               table3_name));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn, table1_name, -1, 9 /* mutations */));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn, table2_name, -1, 9 /* mutations */));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn2, table3_name, -1, 9 /* mutations */));

  // INSERT more rows into three tables to make their mutation counts greater than
  // their analyze thresholds to trigger ANALYZE.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(10, 100) AS s",
                               table1_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(10, 20) AS s",
                               table2_name));
  ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(10, 30) AS s",
                               table3_name));
  ASSERT_OK(WaitForTableReltuples(conn, table1_name, 100));
  ASSERT_OK(WaitForTableReltuples(conn, table2_name, 20));
  ASSERT_OK(WaitForTableReltuples(conn2, table3_name, 30));

  // After ANALYZE, the new analyze threshold of test_tbl, test_tbl2 and test_tbl3 are
  // 20, 12, and 13, respectively.
  // INSERT 12 rows to all three tables and check analyze is only triggered for test_tbl2.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(101, 112) AS s",
                               table1_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(101, 112) AS s",
                               table2_name));
  ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(101, 112) AS s",
                               table3_name));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn, table1_name, 100, 12 /* mutations */));
  ASSERT_OK(WaitForTableReltuples(conn, table2_name, 32));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn2, table3_name, 30, 12 /* mutations */));

  // After ANALYZE, the analyze threshold of test_tbl, test_tbl2 and test_tbl3 are
  // 20, 13.2, and 13, respectively.
  // INSERT one more row to all three tables and check analyze is only triggered for test_tbl3.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (201, 201)", table1_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (201, 201)", table2_name));
  ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 VALUES (201, 201)", table3_name));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn, table1_name, 100, 13 /* mutations */));
  ASSERT_OK(EnsureAnalyzeNotTriggered(conn, table2_name, 32, 1 /* mutations */));
  ASSERT_OK(WaitForTableReltuples(conn2, table3_name, 43));
}

TEST_F(PgAutoAnalyzeTest, TriggerAnalyzeTableRenameAndDelete) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "test_tbl";
  const std::string table_for_deletion = "test_tbl_delete";
  const std::string new_name = "test_tbl_new";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_for_deletion));

  // The initial value of reltuples for a newly created table is -1 (unknown), and its initial
  // analyze threshold is 10.
  // INSERT one row to populate name cache in auto analyze service.
  ASSERT_OK(WaitForTableReltuples(conn, table_name, -1));
  ASSERT_OK(WaitForTableReltuples(conn, table_for_deletion, -1));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", table_for_deletion));
  // Sleep for enough time to wait for auto analyze service populate name cache.
  auto wait_for_name_cache_ms =
      FLAGS_ysql_node_level_mutation_reporting_interval_ms +
      FLAGS_ysql_cluster_level_mutation_persist_interval_ms * 2 + 5000 * kTimeMultiplier;
  std::this_thread::sleep_for(wait_for_name_cache_ms * 1ms);
  ASSERT_OK(WaitForTableReltuples(conn, table_name, -1));
  ASSERT_OK(WaitForTableReltuples(conn, table_for_deletion, -1));

  // Rename a table to stale table name cache.
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 RENAME TO $1", table_name, new_name));

  // Delete a table to ensure nothing crashes.
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_for_deletion));

  // Insert more rows to trigger analyze. Verify after renaming, the table is analyzed successfully.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(2, 20) AS s",
                               new_name));
  ASSERT_OK(WaitForTableReltuples(conn, new_name, 20));
}

TEST_F(PgAutoAnalyzeTest, TriggerAnalyzeDatabaseRenameAndDelete) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  const std::string dbname = "db2";
  const std::string new_dbname = "db3";
  const std::string dbname_for_deletion = "test_db_delete";
  const std::string table_name = "test_tbl";
  const std::string table_name2 = "test_tbl2";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", dbname));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", dbname_for_deletion));
  {
    auto conn2 = ASSERT_RESULT(ConnectToDB(dbname));
    ASSERT_OK(conn2.ExecuteFormat(table_creation_stmt, table_name));

    // The initial value of reltuples for a newly created table is -1 (unknown), and its initial
    // analyze threshold is 10.
    // INSERT one row to populate name cache in auto analyze service.
    ASSERT_OK(WaitForTableReltuples(conn2, table_name, -1));
    ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", table_name));
    // Sleep for enough time to wait for auto analyze service populate name cache.
    auto wait_for_name_cache_ms =
        FLAGS_ysql_node_level_mutation_reporting_interval_ms +
        FLAGS_ysql_cluster_level_mutation_persist_interval_ms * 2 + 5000 * kTimeMultiplier;
    std::this_thread::sleep_for(wait_for_name_cache_ms * 1ms);
    ASSERT_OK(WaitForTableReltuples(conn2, table_name, -1));
  }
  {
    auto conn2 = ASSERT_RESULT(ConnectToDB(dbname_for_deletion));
    ASSERT_OK(conn2.ExecuteFormat(table_creation_stmt, table_name2));

    // The initial value of reltuples for a newly created table is -1 (unknown), and its initial
    // analyze threshold is 10.
    // INSERT one row to populate name cache in auto analyze service.
    ASSERT_OK(WaitForTableReltuples(conn2, table_name2, -1));
    ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", table_name2));
    // Sleep for enough time to wait for auto analyze service populate name cache.
    auto wait_for_name_cache_ms =
        FLAGS_ysql_node_level_mutation_reporting_interval_ms +
        FLAGS_ysql_cluster_level_mutation_persist_interval_ms * 2 + 5000 * kTimeMultiplier;
    std::this_thread::sleep_for(wait_for_name_cache_ms * 1ms);
    ASSERT_OK(WaitForTableReltuples(conn2, table_name2, -1));
  }

  // Rename a created database to stale database name cache.
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 RENAME TO $1", dbname, new_dbname));

  // Delete a database to ensure nothing crashes.
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", dbname_for_deletion));

  // Insert more rows to trigger analyze. Verify after renaming, the table is analyzed successfully.
  auto conn3 = ASSERT_RESULT(ConnectToDB(new_dbname));
  ASSERT_OK(conn3.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(2, 20) AS s",
                                table_name));
  ASSERT_OK(WaitForTableReltuples(conn3, table_name, 20));
}

// For DDLs inserting/updating/deleting entries of catalog tables, auto analyze service
// should track mutations count of them.
TEST_F(PgAutoAnalyzeTest, CheckDDLMutationsCount) {
  // Set auto analyze threshold to a large number to prevent running ANALYZEs in this test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  auto database_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = 'yugabyte'"));
  auto pg_class_table_id = GetPgsqlTableId(database_oid, kPgClassTableOid);

  // Build template1's relcache init file up front to make sure relcache init file
  // is already built. This avoids a FATAL in the test during shutdown.
  auto template1_conn = ASSERT_RESULT(ConnectToDB("template1"));

  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.Execute("CREATE TABLE my_tbl (k INT)"));
      },
      {{pg_class_table_id, 1}}));
}

// Auto analyze service should skip increasing mutations count for indexes.
TEST_F(PgAutoAnalyzeTest, CheckIndexMutationsCount) {
  // Set auto analyze threshold to a large number to prevent running ANALYZEs in this test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  std::string table_name = "my_tbl";
  std::string index_name = "my_idx";
  std::string unique_index_name = "my_unique_index";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, r1 INT, v1 INT, v2 INT, PRIMARY KEY(h1, r1))", table_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (v1)", index_name, table_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE UNIQUE INDEX $0 ON $1 (v2)", unique_index_name, table_name));

  const auto table_id = ASSERT_RESULT(GetTableId(table_name));
  const auto index_id = ASSERT_RESULT(GetTableId(index_name));
  const auto unique_index_id = ASSERT_RESULT(GetTableId(unique_index_name));

  // Perform a sequence of DMLs on the base table.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table_name] {
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0 SELECT s, s, s, s FROM generate_series(1, 100) AS s", table_name));
        ASSERT_OK(conn.ExecuteFormat(
            "UPDATE $0 SET v1=v1+5 WHERE h1 = 11", table_name));
        ASSERT_OK(conn.ExecuteFormat(
            "DELETE FROM $0 WHERE h1 = 31", table_name));
      },
      {{table_id, 102}}));

  // Verify no mutations counts for index and unique index are collected.
  std::unordered_map<TableId, uint64> table_mutations_in_cql_table;
  GetTableMutationsFromCQLTable(&table_mutations_in_cql_table);
  ASSERT_TRUE(!table_mutations_in_cql_table.contains(index_id));
  ASSERT_TRUE(!table_mutations_in_cql_table.contains(unique_index_id));
}

// Test that auto analyze service cleans up deleted tables' mutations count
// when it detects that these deleted tables are absent in its table name cache.
TEST_F(PgAutoAnalyzeTest, DeletedTableMutationsCount) {
  // Set auto analyze threshold to a large number to prevent running ANALYZEs in this test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "test_tbl";
  const std::string table_name2 = "db2_tbl";
  const std::string table_name3 = "dummy_table";
  const std::string db2 = "db2";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db2));
  std::string table_id, table_id2;
  {
    auto conn2 = ASSERT_RESULT(ConnectToDB(db2));
    ASSERT_OK(conn2.ExecuteFormat(table_creation_stmt, table_name2));

    table_id = ASSERT_RESULT(GetTableId(table_name));
    table_id2 = ASSERT_RESULT(GetTableId(table_name2));

    ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
        [&conn, table_name, &conn2, table_name2] {
          ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1,100) s",
                                        table_name));
          ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1,50) s",
                                        table_name2));
        },
        {{table_id, 100}, {table_id2, 50}}));
  }

  // Drop tables.
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", db2));

  // Increase mutations for a new table to cause name cache refresh.
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name3));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1,10) s",
                               table_name3));

  // Verify the mutations count of tables is deleted from the service table.
  ASSERT_OK(WaitForTableMutationsCleanUp({table_id, table_id2}));
}

TEST_F(PgAutoAnalyzeTest, MutationsCleanupWhenNoNameCacheRefresh) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (h1 INT, v1 INT, PRIMARY KEY(h1))"));
  ASSERT_OK(conn.Execute("CREATE TABLE test2 (h1 INT, v1 INT, PRIMARY KEY(h1))"));

  // Drop table to update catalog version which ensures that pg_yb_catalog_version is present in
  // the name cache of the auto analyze service.
  // Without this manipulation test passes before the fix because DROP TABLE on table "test" would
  // update the catalog version which would result in a mutation to pg_yb_catalog_version. This
  // would cause a name cache refresh on the auto analyze service since this would be the first
  // mutation to pg_yb_catalog_version.
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE test2"));

  auto table_id = ASSERT_RESULT(GetTableId("test"));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn] {
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO test SELECT s, s FROM generate_series(1,2) s"));
      },
      {{table_id, 2}}));

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE test"));
  // ASSERT_OK(WaitForTableMutationsCleanUp({table_id}));
}

// Test that auto analyze service cleans up deleted tables' mutations count
// when it confirms a deleted table is deleted either directly or due to a deleted database.
TEST_F(PgAutoAnalyzeTest, DeletedTableFoundDuringAnalyzeCommand) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.1;

  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "test_tbl";
  const std::string table_name2 = "db2_tbl";
  const std::string db2 = "db2";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db2));
  std::string table_id, table_id2;
  {
    auto conn2 = ASSERT_RESULT(ConnectToDB(db2));
    ASSERT_OK(conn2.ExecuteFormat(table_creation_stmt, table_name2));

    table_id = ASSERT_RESULT(GetTableId(table_name));
    table_id2 = ASSERT_RESULT(GetTableId(table_name2));

    ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
        [&conn, table_name, &conn2, table_name2] {
          ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1,2) s",
                                       table_name));
          ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1,2) s",
                                        table_name2));
        },
        {{table_id, 2}, {table_id2, 2}}));

    // Sleep for few seconds to wait for auto analyze to populate its table_tuple_count_ cache.
    std::this_thread::sleep_for(5s * kTimeMultiplier);

    // The initial analyze threshold for all three tables are 10.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_analyze_deleted_table_secs)
        = 6 * kTimeMultiplier;
    ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
        [&conn, table_name, &conn2, table_name2] {
          auto start_time = MonoTime::Now();
          ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(3,100) s",
                                       table_name));
          ASSERT_OK(conn2.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(3,50) s",
                                        table_name2));
          auto passed = MonoTime::Now() - start_time;
          ASSERT_LE(passed.ToSeconds(), FLAGS_TEST_simulate_analyze_deleted_table_secs);
        },
        {{table_id, 98}, {table_id2, 48}}));
  }

  LOG(INFO) << "Drop table and db";

  // Drop tables.
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", db2));

  LOG(INFO) << "Wait no mutations: " << table_id << " and " << table_id2;

  // Verify the mutations count of tables is deleted from the service table.
  ASSERT_OK(WaitForTableMutationsCleanUp({table_id, table_id2}));

  LOG(INFO) << "Test done";
}

// Test the scenario where the auto analyze service splits four tables into
// two batches and analyzes them using two ANALYZE statments.
TEST_F(PgAutoAnalyzeTest, AnalyzeTablesInBatches) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_batch_size) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sort_auto_analyze_target_table_ids) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  google::SetVLOGLevel("pg_auto_analyze_service", 1);

  const std::string schema_name = "abc";
  const std::string table1_name = "tbl_test";
  const std::string table2_name = "tbl2_test";
  const std::string table3_name = "tbl3_test";
  const std::string table4_name = "tbl4_test";

  auto conn = ASSERT_RESULT(Connect());
  const std::string table_creation_stmt =
      "CREATE TABLE $0.$1 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat("CREATE SCHEMA $0", schema_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, schema_name, table1_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, schema_name, table2_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, schema_name, table3_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, schema_name, table4_name));

  const auto table1_id = ASSERT_RESULT(GetTableId(table1_name));
  const auto table2_id = ASSERT_RESULT(GetTableId(table2_name));
  const auto table3_id = ASSERT_RESULT(GetTableId(table3_name));
  const auto table4_id = ASSERT_RESULT(GetTableId(table4_name));

  StringWaiterLogSink log_waiter1(
      Format("run ANALYZE statement for tables in batch: ANALYZE \"$0\".\"$1\", \"$2\".\"$3\"",
             schema_name, table1_name, schema_name, table2_name));
  StringWaiterLogSink log_waiter2(
      Format("run ANALYZE statement for tables in batch: ANALYZE \"$0\".\"$1\", \"$2\".\"$3\"",
             schema_name, table3_name, schema_name, table4_name));

  // The initial analyze threshold for all tables are 10.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, schema_name, table1_name, table2_name, table3_name, table4_name] {
        ASSERT_OK(conn.Execute("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0.$1 SELECT s, s FROM generate_series(1, 11) AS s",
            schema_name, table1_name));
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0.$1 SELECT s, s FROM generate_series(1, 12) AS s",
            schema_name, table2_name));
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0.$1 SELECT s, s FROM generate_series(1, 13) AS s",
            schema_name, table3_name));
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0.$1 SELECT s, s FROM generate_series(1, 14) AS s",
            schema_name, table4_name));
        ASSERT_OK(conn.Execute("COMMIT"));
      },
      {{table1_id, 11}, {table2_id, 12}, {table3_id, 13}, {table4_id, 14}}));

  ASSERT_OK(log_waiter1.WaitFor(40s));
  ASSERT_OK(log_waiter2.WaitFor(40s));
  ASSERT_OK(WaitForTableReltuples(conn, table1_name, 11));
  ASSERT_OK(WaitForTableReltuples(conn, table2_name, 12));
  ASSERT_OK(WaitForTableReltuples(conn, table3_name, 13));
  ASSERT_OK(WaitForTableReltuples(conn, table4_name, 14));
}

// Create the scenario where a table is deleted when it is about to be analyzed
// by auto analyze service. In this case, we need to successfully fall back to
// analyze each table separately.
TEST_F(PgAutoAnalyzeTest, FallBackToAnalyzeEachTableSeparately) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_batch_size) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  google::SetVLOGLevel("pg_auto_analyze_service", 1);

  const std::string table1_name = "tbl_test";
  const std::string table2_name = "tbl2_test";
  const std::string table3_name = "tbl3_test";
  auto conn = ASSERT_RESULT(Connect());
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table1_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table2_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table3_name));

  const auto table1_id = ASSERT_RESULT(GetTableId(table1_name));
  const auto table2_id = ASSERT_RESULT(GetTableId(table2_name));
  const auto table3_id = ASSERT_RESULT(GetTableId(table3_name));

  // Populate the table_tuple_count_ cache in auto analyze service.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
    [&conn, table1_name, table2_name, table3_name] {
      ASSERT_OK(conn.Execute("BEGIN"));
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 2) AS s",
                                    table1_name));
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 2) AS s",
                                    table2_name));
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 2) AS s",
                                    table3_name));
      ASSERT_OK(conn.Execute("COMMIT"));
    },
    {{table1_id, 2}, {table2_id, 2}, {table3_id, 2}}));

  // The initial analyze threshold for all three tables are 10.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_analyze_deleted_table_secs) = 4;
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table1_name, table2_name, table3_name] {
        ASSERT_OK(conn.Execute("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(3, 100) AS s",
                                     table1_name));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(3, 20) AS s",
                                     table2_name));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(3, 30) AS s",
                                     table3_name));
        ASSERT_OK(conn.Execute("COMMIT"));
      },
      {{table1_id, 98}, {table2_id, 18}, {table3_id, 28}}));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table2_name));

  ASSERT_OK(StringWaiterLogSink("Fall back to analyze each table separately").WaitFor(40s));
  ASSERT_OK(WaitForTableReltuples(conn, table1_name, 100));
  ASSERT_OK(WaitForTableReltuples(conn, table3_name, 30));
}

TEST_F(PgAutoAnalyzeTest, DisableAndReEnableAutoAnalyze) {
  // Adjust auto-analyze threshold to a small value so that we can trigger ANALYZE easily.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  auto conn = ASSERT_RESULT(Connect());
  auto db_name = "abc";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  conn = ASSERT_RESULT(ConnectToDB(db_name));
  const std::string table_name = "test_tbl";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 1) AS s",
                               table_name));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 1));

  // Disable auto analyze.
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 SET yb_disable_auto_analyze='on'", db_name));

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(2, 100) AS s",
                               table_name));

  ASSERT_OK(WaitForTableReltuples(conn, table_name, 1, true /* ensure_analyze_not_triggered */));

  // Re-enable auto analyze.
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 SET yb_disable_auto_analyze='off'", db_name));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 100));
}

// Test for one edge case where auto analyze persistently analyzes a deleted table whose mutations
// count satisfies its analyze threshold before deletion.
// Imagine we have a table called test_tbl and its analyze threshold is 20.
// One example scenario is:
// In auto analyze service periodic task iteration 1:
// (1) test_tbl mutations count increases 15 (ReadTableMutations)
// (2) table_id_to_name_ loads its name into cache (GetTablePGSchemaAndName)
// (3) table_tuple_count_ loads its reltuples (FetchUnknownReltuples)
// In subsequent periodic task iteration 2:
// (1) test_tbl mutations count increases 5 -> 20 in total (ReadTableMutations)
// (2) delete test_tbl
// (3) table_id_to_name_ erases its name from cache (GetTablePGSchemaAndName)
// (4) deleted test_tbl satisfies its analyze threshold (DetermineTablesForAnalyze)
// (5) auto analyze service tries to analyze deleted test_tbl, but its name isn't in
//     table_id_to_name_ cache (DoAnalyzeOnCandidateTables)
TEST_F(PgAutoAnalyzeTest, MutationsCleanupForDeletedAnalyzeTargetTable) {
  google::SetVLOGLevel("pg_auto_analyze_service", 5);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 20;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  const std::string db_name = "yugabyte";
  auto conn = ASSERT_RESULT(Connect());
  // Disable auto analyze from running ANALYZEs.
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 SET yb_disable_auto_analyze='on'", db_name));
  const std::string table_name = "test_tbl";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));
  const auto table_id = ASSERT_RESULT(GetTableId(table_name));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table_name] {
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(1, 15) AS s",
                                     table_name));
      },
      {{table_id, 15}}));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table_name] {
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT s, s FROM generate_series(16, 20) AS s",
                                     table_name));
      },
      {{table_id, 5}}));
  const auto pg_class_id = ASSERT_RESULT(GetTableId("pg_class", db_name));
  const auto pg_db_role_setting_id = ASSERT_RESULT(GetTableId("pg_db_role_setting"));

  // DROP TABLE modifies pg_class resulting in the name cache table_id_to_name_ being refreshed.
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, table_name, db_name] {
        ASSERT_OK(conn.Execute("BEGIN"));
        ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
        // Re-enable auto analyze.
        ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 SET yb_disable_auto_analyze='off'",
                                     db_name));
        ASSERT_OK(conn.Execute("COMMIT"));
      },
      {{pg_class_id, 2}, {pg_db_role_setting_id, 1}}));

  ASSERT_OK(WaitForTableMutationsCleanUp({table_id}));
}

TEST_F(PgAutoAnalyzeTest, DDLsInParallelWithAutoAnalyze) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_after_table_analyze_ms) = 10;

  auto conn = ASSERT_RESULT(Connect());
  auto db_name = "abc";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  conn = ASSERT_RESULT(ConnectToDB(db_name));
  const std::string table_name = "test_tbl";
  const std::string table2_name = "test_tbl2";
  const std::string table3_name = "test_tbl3";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, v1 INT DEFAULT 5, PRIMARY KEY(h1))", table_name));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, v1 INT DEFAULT 5, PRIMARY KEY(h1))", table2_name));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, db_name, table_name, &stop = thread_holder.stop_flag()] {
    auto conn = ASSERT_RESULT(ConnectToDB(db_name));
    auto num_inserts = 0;
    while (!stop.load(std::memory_order_acquire)) {
      auto status = conn.ExecuteFormat("INSERT INTO $0 (h1) VALUES ($1)", table_name, num_inserts);
      if (status.ToString().find("schema version mismatch") == std::string::npos) {
        ASSERT_OK(status);
        num_inserts++;
      }
    }
    ASSERT_OK(WaitFor([&conn, table_name, num_inserts]() -> Result<bool> {
          const std::string format_query = "SELECT reltuples FROM pg_class WHERE relname = '$0'";
          auto res = VERIFY_RESULT(conn.FetchFormat(format_query, table_name));
          auto tuples = VERIFY_RESULT(GetValue<float>(res.get(), 0, 0));
          LOG(INFO) << "Saw " << tuples << " reltuples";
          return num_inserts == tuples;
        }, 10s * kTimeMultiplier,
        Format("Check expected reltuples vs actual reltuples (%0)", num_inserts)));
  });

  // Perform DDLs on another table to avoid read restart errors.
  ASSERT_OK(conn.Execute("SET yb_max_query_layer_retries = 0"));
  ASSERT_OK(conn.ExecuteFormat("CREATE INDEX idx ON $0 (v1)", table2_name));
  ASSERT_OK(conn.ExecuteFormat("DROP INDEX idx"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN v2 INT", table2_name));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN v2", table2_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (h1 INT PRIMARY KEY REFERENCES $1(h1))",
                                 table3_name, table_name));

  thread_holder.Stop();
  thread_holder.JoinAll();
}

TEST_F(PgAutoAnalyzeTest, AutoAnalyzeAfterTableRewrite) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;

  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "test_tbl";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, PRIMARY KEY(h1))", table_name));

  // INSERT multiple rows and truncate table
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 50)", table_name));
  ASSERT_OK(conn.ExecuteFormat("TRUNCATE TABLE $0", table_name));

  // Check if auto analyze can analyze the table after table rewrite operation
  auto table_id = ASSERT_RESULT(GetTableId(table_name));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
    [&conn, table_name] {
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 1000)",
                                    table_name));
    },
    {{table_id, 1000}}));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 1000));

  ASSERT_OK(conn.ExecuteFormat("TRUNCATE TABLE $0", table_name));
  table_id = ASSERT_RESULT(GetTableId(table_name));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
    [&conn, table_name] {
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 2000)",
                                    table_name));
    },
    {{table_id, 2000}}));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 2000));
}

// Make sure auto analyze can run ANALYZEs on mapped relations. This implies auto analyze can query
// their reltuples entries using OID successfully.
TEST_F(PgAutoAnalyzeTest, AutoAnalyzeForMappedRelations) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;

  const std::string pg_class_name = "pg_class";
  const std::string table_creation_stmt = "CREATE TABLE table_$0 (h1 INT)";
  auto conn = ASSERT_RESULT(Connect());
  int initial_count = static_cast<int>(ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
    Format("SELECT count(*) FROM $0", pg_class_name))));
  const int num1_tables = 5;
  for (int i = 0; i < num1_tables; ++i) {
    ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, i));
  }
  ASSERT_OK(WaitForTableReltuples(conn, pg_class_name, initial_count + num1_tables));

  const int num2_tables = 8;
  for (int i = 0; i < num2_tables; ++i) {
    ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, num1_tables + i));
  }
  ASSERT_OK(WaitForTableReltuples(conn, pg_class_name, initial_count + num1_tables + num2_tables));
}

// Test the default cooldown scale factor.
// The timing checks are skipped in ASAN/TSAN builds because the timing becomes difficult to
// predict.
TEST_F(PgAutoAnalyzeTest, PerTableCooldown) {
  auto conn = ASSERT_RESULT(Connect());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_auto_analyze_max_history_entries) = 100;

  for (auto scale_factor : {1.5, 2.0, 3.0}) {
    auto test_duration = 20s;
    auto min_analyze_interval = 100ms;

    LOG(INFO) << "Testing per-table cooldown with scale factor " << scale_factor;

    // Adjust auto-analyze threshold to a small value so that we can trigger ANALYZE easily.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) =
        scale_factor;

    const std::string table_name =
        "test_tbl_" + std::to_string(static_cast<int>(scale_factor * 10));
    const std::string table_creation_stmt =
        "CREATE TABLE $0 AS SELECT s AS h1, s AS v1 FROM generate_series(1, 1000) AS s";
    // In legacy DDL mode (non-NDEBUG builds), an auto-ANALYZE that commits a catalog version bump
    // while this DDL runs makes it fail with a read restart that the query layer never retries
    // for DDLs (see https://github.com/yugabyte/yugabyte-db/issues/28391).
    Status last_retryable_error;
    auto create_status = WaitFor([&]() -> Result<bool> {
      auto s = conn.ExecuteFormat(table_creation_stmt, table_name);
      if (s.ok()) {
        return true;
      }
      if (!IsRetryable(s)) {
        return s;
      }
      LOG(WARNING) << "Retrying CREATE TABLE AS: " << s;
      last_retryable_error = std::move(s);
      return false;
    }, 30s, "Create table");
    ASSERT_TRUE(create_status.ok())
        << create_status.ToString() << "; last retryable error: "
        << last_retryable_error.ToString();
    auto start_time = std::chrono::system_clock::now();

    while (std::chrono::system_clock::now() - start_time < test_duration) {
      // A concurrent auto-analyze ANALYZE bumps the catalog version and reads this table while
      // this heavy full-table UPDATE runs, so an individual autocommit statement can fail
      // transiently (e.g. catalog version mismatch or a conflict). The loop only needs to
      // accumulate mutations to keep ANALYZE coming off cooldown, so tolerate such errors and
      // keep going instead of failing the whole test on one transient statement error.
      auto update_status = conn.ExecuteFormat("UPDATE $0 SET v1 = v1 + 1", table_name);
      if (!update_status.ok()) {
        LOG(WARNING) << "Ignoring transient UPDATE failure: " << update_status;
      }
    }

    // The cooldown starts with min_analyze_interval and scales by scale_factor each time.
    // We should be doing enough updates to trigger analyze every time it comes off cooldown.
    // The number of analyzes triggered is then floor(log(test_duration /
    // min_analyze_interval)/log(scale_factor)).
    auto expected_analyzes =
        std::floor(std::log(test_duration / min_analyze_interval) / std::log(scale_factor));
    LOG(INFO) << "Expecting " << expected_analyzes << " analyzes";

    auto table_id_to_info_maps = ASSERT_RESULT(GetAutoAnalyzeInfoFromCQLTable());
    auto table_id = ASSERT_RESULT(GetTableId(table_name));
    stateful_service::AutoAnalyzeInfo info = table_id_to_info_maps[table_id];

    std::stringstream ss;
    for (size_t i = 1; i < info.analyze_history.size(); i++) {
      auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(
          info.analyze_history[i].timestamp - info.analyze_history[i - 1].timestamp);
      ss << yb::ToString(diff) << " ";
    }
    LOG(INFO) << "Analyze intervals: " << ss.str();

    // Make sure we're at least close to the expected number of analyzes.
    // Auto-analyze often takes longer than FLAGS_ysql_cluster_level_mutation_persist_interval_ms
    // to run, so we allow for some wiggle room here. For ASAN/TSAN builds, the timing
    // is too unpredictable, so we don't even try to check the analyze history.
    if (!IsSanitizer()) {
      ASSERT_LE(info.analyze_history.size(), expected_analyzes * 2);
      ASSERT_GE(info.analyze_history.size(), expected_analyzes / 2);

      std::chrono::microseconds expected_cooldown = min_analyze_interval;
      for (size_t i = 0; i < info.analyze_history.size(); i++) {
        LOG(INFO) << "Analyze " << i << " at " << expected_cooldown;
        ASSERT_EQ(info.analyze_history[i].cooldown, expected_cooldown);
        expected_cooldown =
            std::chrono::duration_cast<std::chrono::microseconds>(expected_cooldown * scale_factor);
      }
    }
  }
}

// Make sure auto analyze retrys failed ANALYZE.
TEST_F(PgAutoAnalyzeTest, AutoAnalyzeRetryAnalyze) {
  // Remove cooldown and reduce auto analyze threshold to run ANALYZEs more frequently.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 500;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_max_retry_backoff) = 2;

  const std::string table_name = "test";
  const std::string table2_name = "test2";
  const std::string index_name = "idx";
  const std::string table_creation_stmt = "CREATE TABLE $0 (k int PRIMARY KEY)";
  const int num_rows = 1000;
  auto conn = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, table2_name));
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn2, &thread_holder, &table2_name, &index_name]() {
    while (!thread_holder.stop_flag()) {
      ASSERT_OK(conn2.ExecuteFormat("CREATE INDEX $0 on $1(k)", index_name, table2_name));
      ASSERT_OK(conn2.ExecuteFormat("DROP INDEX $0", index_name));
    }
  });
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, $1)",
                               table_name, num_rows));
  // Sleep for a few seconds to let auto analyze retry a few times due to concurrent DDLs.
  std::this_thread::sleep_for(5s);
  thread_holder.Stop();
  // Verify auto analyze works as expected.
  ASSERT_OK(WaitForTableReltuples(conn, table_name, num_rows));
}

TEST_F(PgAutoAnalyzeTest, AutoAnalyzeObservability) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 200;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;
  const int cooldown_value = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = cooldown_value;

  const std::string schema_name = "test_schema";
  const std::string table_name = "test";
  const std::string table_creation_stmt = "CREATE TABLE $0.$1 (k int)";
  const int num_rows = 150;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE SCHEMA $0", schema_name));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, schema_name, table_name));
  const auto table_id = ASSERT_RESULT(GetTableId(table_name));
  const auto table_oid = ASSERT_RESULT(GetPgsqlTableOid(table_id));
  ASSERT_OK(ExecuteStmtAndCheckMutationCounts(
      [&conn, schema_name, table_name, num_rows] {
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0.$1 SELECT generate_series(1, $2)",
                                     schema_name, table_name, num_rows));
      },
      {{table_id, num_rows}}));
  // Check SQL function output
  auto [schemaname, relname, mutations, last_analyze_info] =
    ASSERT_RESULT((conn.FetchRow<std::string, std::string, pgwrapper::PGUint64,
                                 std::optional<std::string>>(
      Format("SELECT schemaname, relname, mutations, last_analyze_info::TEXT FROM "
             "yb_stat_auto_analyze() WHERE relid = '$0'", table_oid))));
  ASSERT_EQ(schema_name, schemaname);
  ASSERT_EQ(table_name, relname);
  ASSERT_EQ(num_rows, mutations);
  ASSERT_TRUE(!last_analyze_info.has_value());

  auto start_time = GetCurrentTimeMicros();
  // Trigger ANALYZE
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0.$1 SELECT generate_series(1, $2)",
                               schema_name, table_name, num_rows));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 2 * num_rows));
  // The service records analyze history only after ANALYZE has updated reltuples.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    last_analyze_info = VERIFY_RESULT((conn.FetchRow<std::optional<std::string>>(
        Format("SELECT last_analyze_info::TEXT FROM yb_stat_auto_analyze() "
               "WHERE relid = '$0'", table_oid))));
    return last_analyze_info.has_value();
  }, 30s * kTimeMultiplier, "Wait for last_analyze_info"));
  // Parse Json and Verify
  common::Jsonb jsonb;
  ASSERT_OK(jsonb.FromString(*last_analyze_info));
  rapidjson::Document doc;
  ASSERT_OK(jsonb.ToRapidJson(&doc));
  ASSERT_TRUE(doc.HasMember(stateful_service::PgAutoAnalyzeService::kAnalyzeHistoryKey)
              && doc[stateful_service::PgAutoAnalyzeService::kAnalyzeHistoryKey].IsArray());
  const auto& history_array = doc[stateful_service::PgAutoAnalyzeService::kAnalyzeHistoryKey];
  ASSERT_EQ(1, history_array.Size());
  const auto& history_event = history_array.GetArray()[0];
  ASSERT_TRUE(history_event.IsObject() && history_event.HasMember("timestamp")
              && history_event.HasMember("cooldown"));
  ASSERT_LT(start_time, history_event["timestamp"].GetInt64());
  // cooldown value is stored in microseconds and its flag value is in unit of miliseconds.
  ASSERT_EQ(1000 * cooldown_value, history_event["cooldown"].GetInt64());

  // Auto-analyze on this node should publish last_autoanalyze, not last_analyze.
  auto [has_last_analyze, has_last_autoanalyze, analyze_count, autoanalyze_count] =
      ASSERT_RESULT((conn.FetchRow<bool, bool, PGUint64, PGUint64>(
          Format("SELECT last_analyze IS NOT NULL, last_autoanalyze IS NOT NULL, "
                 "analyze_count, autoanalyze_count "
                 "FROM pg_stat_user_tables WHERE schemaname = '$0' AND relname = '$1'",
                 schema_name, table_name))));
  ASSERT_FALSE(has_last_analyze);
  ASSERT_TRUE(has_last_autoanalyze);
  ASSERT_EQ(0, analyze_count);
  ASSERT_GE(autoanalyze_count, 1);
}

// yb_stat_auto_analyze must keep reporting pg_class.oid after a rewrite, when
// the service table key is the new relfilenode.
TEST_F(PgAutoAnalyzeTest, StatAutoAnalyzeAfterTableRewrite) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 50;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;

  const std::string table_name = "rewrite_obs";
  const int num_rows = 80;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k int)", table_name));

  const auto table_oid = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
      Format("SELECT '$0'::regclass::oid", table_name)));
  const auto relfilenode_before = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
      Format("SELECT relfilenode FROM pg_class WHERE oid = $0", table_oid)));
  ASSERT_EQ(table_oid, relfilenode_before);

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT generate_series(1, $1)", table_name, num_rows));
  ASSERT_OK(WaitFor([&conn, table_oid, table_name]() -> Result<bool> {
    auto row = conn.FetchRow<std::string>(
        Format("SELECT relname FROM yb_stat_auto_analyze() WHERE relid = $0", table_oid));
    return row.ok() && *row == table_name;
  }, 30s * kTimeMultiplier, "table appears in yb_stat_auto_analyze"));

  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ALTER COLUMN k TYPE bigint", table_name));

  const auto oid_after = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", table_name)));
  const auto relfilenode_after = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
      Format("SELECT relfilenode FROM pg_class WHERE oid = $0", table_oid)));
  ASSERT_EQ(table_oid, oid_after);
  ASSERT_NE(relfilenode_after, table_oid);

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT generate_series(1, $1)", table_name, num_rows));
  ASSERT_OK(WaitFor([&conn, table_oid, table_name]() -> Result<bool> {
    auto row = conn.FetchRow<std::string>(
        Format("SELECT relname FROM yb_stat_auto_analyze() WHERE relid = $0", table_oid));
    return row.ok() && *row == table_name;
  }, 30s * kTimeMultiplier, "rewritten table still visible by oid"));

  const auto row_count = ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_stat_auto_analyze() WHERE relid = $0", table_oid)));
  ASSERT_EQ(row_count, 1);
}

// Verify that setting yb_auto_analyze_enabled=false on a table prevents auto analyze from running
// on that table, while other tables are still analyzed. Also verify that re-enabling
// yb_auto_analyze_enabled allows the table to be analyzed again.
TEST_F(PgAutoAnalyzeTest, PerTableAutoAnalyzeEnabledFalse) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0.01;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;

  auto conn = ASSERT_RESULT(Connect());
  const std::string enabled_table = "enabled_tbl";
  const std::string disabled_table = "disabled_tbl";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, enabled_table));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, disabled_table));

  ASSERT_OK(
      conn.ExecuteFormat("ALTER TABLE $0 SET (yb_auto_analyze_enabled = false)", disabled_table));

  // Insert one row per table to populate name cache and reltuples, reloptions caches.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", enabled_table));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", disabled_table));
  auto wait_for_cache_ms =
      FLAGS_ysql_node_level_mutation_reporting_interval_ms +
      FLAGS_ysql_cluster_level_mutation_persist_interval_ms * 2 + 5000 * kTimeMultiplier;
  std::this_thread::sleep_for(wait_for_cache_ms * 1ms);

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(2, 100) AS s", enabled_table));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(2, 100) AS s", disabled_table));

  ASSERT_OK(WaitForTableReltuples(conn, enabled_table, 100));
  ASSERT_OK(
      WaitForTableReltuples(conn, disabled_table, -1, true /* ensure_analyze_not_triggered */));

  // Re-enable auto analyze. The accumulated mutations should now trigger analyze.
  ASSERT_OK(
      conn.ExecuteFormat("ALTER TABLE $0 SET (yb_auto_analyze_enabled = true)", disabled_table));
  ASSERT_OK(WaitForTableReltuples(conn, disabled_table, 100));
}

// Verify that per-table yb_auto_analyze_threshold and yb_auto_analyze_scale_factor
// override the global ysql_auto_analyze_threshold and ysql_auto_analyze_scale_factor flags.
TEST_F(PgAutoAnalyzeTest, PerTableAnalyzeThreshold) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 50;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;

  auto conn = ASSERT_RESULT(Connect());
  const std::string low_threshold_table = "low_threshold_tbl";
  const std::string high_threshold_table = "high_threshold_tbl";
  const std::string table_creation_stmt =
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))";
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, low_threshold_table));
  ASSERT_OK(conn.ExecuteFormat(table_creation_stmt, high_threshold_table));

  // Per-table low threshold of 5 (below global 50) should trigger analyze sooner.
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE $0 SET (yb_auto_analyze_threshold = 5, "
      "yb_auto_analyze_scale_factor = 0)",
      low_threshold_table));
  // Per-table threshold of 1000 (above global 50) should prevent premature analyze.
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE $0 SET (yb_auto_analyze_threshold = 1000)", high_threshold_table));

  ASSERT_OK(WaitForTableReltuples(conn, low_threshold_table, -1));
  ASSERT_OK(WaitForTableReltuples(conn, high_threshold_table, -1));

  // Insert 20 rows: above per-table low threshold (5) but below both global (50) and
  // per-table high (1000).
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(1, 20) AS s", low_threshold_table));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(1, 20) AS s", high_threshold_table));

  ASSERT_OK(WaitForTableReltuples(conn, low_threshold_table, 20));
  ASSERT_OK(WaitForTableReltuples(
      conn, high_threshold_table, -1, true /* ensure_analyze_not_triggered */));
}

// Verify that per-table cooldown settings (yb_auto_analyze_cooldown_scale_factor,
// yb_auto_analyze_min_cooldown, yb_auto_analyze_max_cooldown) override the global flags.
// A table with a very short cooldown should be analyzed again quickly.
TEST_F(PgAutoAnalyzeTest, PerTableCooldownSettings) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  // Global cooldown: 10 minutes so that without per-table override, re-analyze won't happen
  // quickly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = 600000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_max_cooldown_per_table) = 600000;

  auto conn = ASSERT_RESULT(Connect());
  const std::string fast_table = "fast_cooldown_tbl";
  // Per-table: min 100ms, max 200ms, scale 1
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1)) "
      "WITH (yb_auto_analyze_min_cooldown = 100, "
      "yb_auto_analyze_max_cooldown = 200, "
      "yb_auto_analyze_cooldown_scale_factor = 1)",
      fast_table));

  // First batch: trigger initial analyze.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(1, 10) AS s", fast_table));
  ASSERT_OK(WaitForTableReltuples(conn, fast_table, 10));

  // Second batch: despite the 600s global cooldown, per-table 100ms cooldown allows re-analyze.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(11, 30) AS s", fast_table));
  ASSERT_OK(WaitForTableReltuples(conn, fast_table, 30));
}

// Verify that ALTER TABLE SET can change per-table cooldown settings.
TEST_F(PgAutoAnalyzeTest, AlterTableCooldownSettings) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_threshold) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_scale_factor) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_cooldown_per_table_scale_factor) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_min_cooldown_per_table) = 600000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_auto_analyze_max_cooldown_per_table) = 600000;

  auto conn = ASSERT_RESULT(Connect());
  const std::string table_name = "alter_cooldown_tbl";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (h1 INT, v1 INT, PRIMARY KEY(h1))", table_name));

  // Trigger initial analyze under the 600s global cooldown.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(1, 10) AS s", table_name));
  ASSERT_OK(WaitForTableReltuples(conn, table_name, 10));

  // With the global cooldown, this should NOT trigger re-analyze within 10 mins.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT s, s FROM generate_series(11, 30) AS s", table_name));
  std::this_thread::sleep_for(3s);
  ASSERT_OK(WaitForTableReltuples(
      conn, table_name, 10, true /* ensure_analyze_not_triggered */));

  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE $0 SET ("
      "yb_auto_analyze_min_cooldown = 100, "
      "yb_auto_analyze_max_cooldown = 200, "
      "yb_auto_analyze_cooldown_scale_factor = 1)", table_name));

  ASSERT_OK(WaitForTableReltuples(conn, table_name, 30));
}

class PgConcurrentDDLAnalyzeTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // we want to trigger ANALYZE explicitly similar to what auto analyze would have
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    options->extra_tserver_flags.push_back("--ysql_yb_user_ddls_preempt_auto_analyze=true");
    // The test verifies a long ANALYZE can be interrupted by another DDL. However, table lock
    // prevents this so we're disabling it to keep the test's original intent.
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);

    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vmodule) = "libpq_utils*=1";
  }

  void testConcurrentDDLAnalyze() {
    const std::string another_db_name = "another_db";
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto* ts2 = cluster_->tserver_daemons()[1];
    auto* ts3 = cluster_->tserver_daemons()[2];

    auto conn1 = ASSERT_RESULT(PGConnBuilder({
                                                 .host = ts1->bind_host(),
                                                 .port = ts1->ysql_port(),
                                             })
                                   .Connect());
    auto conn2 = ASSERT_RESULT(PGConnBuilder({
                                                 .host = ts2->bind_host(),
                                                 .port = ts2->ysql_port(),
                                             })
                                   .Connect());

    ASSERT_OK(conn1.Execute("CREATE DATABASE " + another_db_name));
    ASSERT_OK(conn1.Execute("CREATE ROLE role1"));

    for (int i = 1; i <= 3; i++) {
      ASSERT_OK(conn1.Execute(
          "CREATE TABLE test" + std::to_string(i) +
          "(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
      ASSERT_OK(conn1.Execute(
          "INSERT INTO test" + std::to_string(i) + " (SELECT * FROM generate_series(1,10))"));
    }
    // All DDLs on conn1 are delayed 20s prior to commit. Top-level retries are disabled.
    ASSERT_OK(conn1.Execute(
        "SET yb_test_delay_next_ddl=" + wait_time_str + "; SET yb_max_query_layer_retries=0;" +
        "SET log_min_messages=DEBUG1"));
    ASSERT_OK(conn2.Execute("SET yb_max_query_layer_retries=0; SET log_min_messages=DEBUG1;"));

    // Case: A long (auto) ANALYZE can be interrupted by any later regular DDL
    TestThreadHolder thread_holder;
    thread_holder.AddThreadFunctor([&conn1]() -> void {
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
      ASSERT_NOK(conn1.Execute("ANALYZE test1, test2"));
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
    });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    ASSERT_OK(conn2.Execute("CREATE TABLE test4(k INT PRIMARY KEY REFERENCES test3(k))"));
    thread_holder.JoinAll();

    // Case: A long (auto) ANALYZE is not interrupted by DISCARD ALL
    auto pooler_conn = ASSERT_RESULT(PGConnBuilder({
                                                       .host = ts2->bind_host(),
                                                       .port = ts2->ysql_port(),
                                                   })
                                         .Connect());
    thread_holder.AddThreadFunctor([&conn1]() -> void {
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
      ASSERT_OK(conn1.Execute("ANALYZE test1, test2"));
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
    });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    for (int i = 0; i < 20; ++i) {
      ASSERT_OK(pooler_conn.Execute("DISCARD ALL"));
    }
    thread_holder.JoinAll();

    // Case: (auto) ANALYZE is not interrupted by a long DISCARD ALL. DISCARD ALL resets session
    // GUCs before it commits, so the delay must come from a role default.
    ASSERT_OK(conn2.Execute("CREATE ROLE pooler LOGIN"));
    ASSERT_OK(conn2.Execute("ALTER ROLE pooler SET yb_test_delay_next_ddl=" + wait_time_str));
    auto delayed_pooler_conn = ASSERT_RESULT(PGConnBuilder({
                                                               .host = ts3->bind_host(),
                                                               .port = ts3->ysql_port(),
                                                               .user = "pooler",
                                                           })
                                                 .Connect());
    thread_holder.AddThreadFunctor([&delayed_pooler_conn]() -> void {
      ASSERT_OK(delayed_pooler_conn.Execute("DISCARD ALL"));
    });
    ASSERT_OK(LogWaiter(ts3, wait_string).WaitFor(30s));
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
    // Join before asserting: the thread is still using delayed_pooler_conn.
    auto analyze_status = conn2.Execute("ANALYZE test1, test2");
    thread_holder.JoinAll();
    ASSERT_OK(analyze_status);
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));

    // Case: A long regular DDL cannot be interrupted by (auto) ANALYZE
    thread_holder.AddThreadFunctor(
        [&conn1]() -> void { ASSERT_OK(conn1.Execute("ALTER TABLE test3 ADD COLUMN v1 INT")); });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
    ASSERT_NOK(conn2.Execute("ANALYZE test1, test2"));
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
    thread_holder.JoinAll();

    auto another_db_conn = ASSERT_RESULT(
        pgwrapper::PGConnBuilder(
            {.host = ts3->bind_host(), .port = ts3->ysql_port(), .dbname = another_db_name})
            .Connect());
    ASSERT_OK(
        another_db_conn.Execute("SET yb_max_query_layer_retries=0; SET log_min_messages=DEBUG1;"));
    ASSERT_OK(another_db_conn.Execute(
        "CREATE TABLE " + another_db_name +
        "_test1(k INT PRIMARY KEY, v INT) split into 1 tablets"));

    // Case: Non-global DDL in different databases can run concurrently
    thread_holder.AddThreadFunctor(
        [&conn1]() -> void { ASSERT_OK(conn1.Execute("ALTER TABLE test1 ADD COLUMN v1 INT")); });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    ASSERT_OK(
        another_db_conn.Execute("ALTER TABLE " + another_db_name + "_test1 ADD COLUMN v1 INT"));
    thread_holder.JoinAll();

    // Case: A long (auto) ANALYZE can be interrupted by a global DDL in another database
    thread_holder.AddThreadFunctor([&conn1]() -> void {
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
      ASSERT_NOK(conn1.Execute("ANALYZE test1, test2"));
      ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
    });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    ASSERT_OK(another_db_conn.Execute("ALTER ROLE role1 SET log_min_messages=DEBUG1"));
    thread_holder.JoinAll();

    // Case: A long running global DDL in a different database cannot be interrupted by (auto)
    // ANALYZE
    ASSERT_OK(another_db_conn.Execute("SET yb_test_delay_next_ddl=" + wait_time_str + ";"));
    thread_holder.AddThreadFunctor([&another_db_conn]() -> void {
      ASSERT_OK(another_db_conn.Execute("ALTER ROLE role1 SET log_min_messages=DEBUG2"));
    });
    ASSERT_OK(LogWaiter(ts3, wait_string).WaitFor(30s));
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=true;"));
    ASSERT_NOK(conn2.Execute("ANALYZE test1, test2"));
    ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=false;"));
    thread_holder.JoinAll();
  }

  const std::string wait_string = "sleeping for 20000000 us before next ddl";
  const std::string wait_time_str = "'20s'";
};

TEST_F(PgConcurrentDDLAnalyzeTest, ConcurrentDDLAnalyze) { testConcurrentDDLAnalyze(); }

TEST_F(PgConcurrentDDLAnalyzeTest, ConcurrentDDLWithinTxnAnalyze) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto* ts2 = cluster_->tserver_daemons()[1];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
                                                 .host = ts1->bind_host(),
                                                 .port = ts1->ysql_port(),
                                             })
                                   .Connect());
    auto conn2 = ASSERT_RESULT(PGConnBuilder({
                                                 .host = ts2->bind_host(),
                                                 .port = ts2->ysql_port(),
                                             })
                                   .Connect());
    for (int i = 1; i <= 4; i++) {
      ASSERT_OK(conn1.ExecuteFormat(
          "CREATE TABLE test$0 (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS", i));
      ASSERT_OK(conn1.ExecuteFormat("INSERT INTO test$0 (SELECT * FROM generate_series(1,10))", i));
    }

    // All DDLs on conn1 are delayed 20s prior to commit. Top-level retries are disabled.
    ASSERT_OK(conn1.ExecuteFormat(
        "SET yb_test_delay_next_ddl=$0; SET yb_max_query_layer_retries=0;"
        "SET log_min_messages=DEBUG1", wait_time_str));
    ASSERT_OK(conn2.Execute("SET yb_max_query_layer_retries=0; SET log_min_messages=DEBUG1;"));

    TestThreadHolder thread_holder;
    // Case: A regular DDL within a txn block cannot be interrupted by (auto) ANALYZE
    thread_holder.AddThreadFunctor([&conn1]() -> void {
        ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
        ASSERT_NOK(conn1.Execute("ANALYZE test1, test2"));
        ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=false"));
    });
    ASSERT_OK(LogWaiter(ts1, wait_string).WaitFor(30s));
    ASSERT_OK(conn2.Execute("BEGIN"));
    ASSERT_OK(conn2.Execute("INSERT INTO test3 SELECT i, i FROM generate_series(11,100) i"));
    ASSERT_OK(conn2.Execute("ALTER TABLE test4 ADD COLUMN v2 INT"));
    ASSERT_OK(conn2.Execute("COMMIT"));
    thread_holder.JoinAll();
}

class PgConcurrentCreateIndexTest : public PgConcurrentDDLAnalyzeTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // The master leader rejects WaitForYsqlBackendsCatalogVersion until the lease TTL has passed
    // since it became leader, which can be after CREATE INDEX starts waiting. Make the wait timeout
    // cover that window plus the time needed for the wait itself.
    constexpr int kLeaseTtlMs = 10000;
    options->extra_tserver_flags.emplace_back(
            Format("--ysql_yb_wait_for_backends_catalog_version_timeout=$0",
                   kLeaseTtlMs + 5000 * kTimeMultiplier));
    options->extra_tserver_flags.emplace_back(
            "--wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms=1000");
    options->extra_master_flags.emplace_back(
            Format("--master_ysql_operation_lease_ttl_ms=$0", kLeaseTtlMs));
    PgConcurrentDDLAnalyzeTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F(PgConcurrentCreateIndexTest, ConcurrentCreateIndex) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto* ts2 = cluster_->tserver_daemons()[1];
    // Set the read buffer memory limit so that we can successfully establish a connection, but
    // fail ANALYZEing a table with large primary keys. The value must sit between the largest
    // single message needed to open a connection (the relcache preload, ~4.5MB) and the ~7.2MB
    // ANALYZE payload below; a connection cannot be established at all if it is under the former.
    ts2->AddExtraFlag("read_buffer_memory_limit", "5000000");
    // Shutdown() is needed before calling Restart().
    ts2->Shutdown();
    ASSERT_OK(ts2->Restart());
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    const uint64_t pg_auth_key = ASSERT_RESULT(GetPostgresAuthKey(ts2));
    auto conn2 = ASSERT_RESULT(
        pgwrapper::CreateInternalPGConnBuilder(
            HostPort(ts2->bind_host(), ts2->ysql_port()), "yugabyte",
            pgwrapper::PGConnSettings::kDefaultUser, pg_auth_key,
            /*deadline=*/std::nullopt,
            pgwrapper::YbInternalConnKindWireName::kAutoAnalyze)
            .Connect());

    ASSERT_OK(conn1.Execute("CREATE TABLE test (k TEXT PRIMARY KEY)"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    TestThreadHolder thread_holder;
    CountDownLatch latch{1};
    thread_holder.AddThreadFunctor([&conn2, &latch]() -> void {
        const auto backend_type =
            ASSERT_RESULT(conn2.FetchRow<std::string>("SELECT backend_type FROM pg_stat_activity "
                                                       "WHERE pid = pg_backend_pid()"));
        ASSERT_EQ(backend_type, "yb auto analyze backend");
        ASSERT_OK(conn2.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
        latch.CountDown();
        auto status = conn2.Execute("ANALYZE test");
    });
    // Wait for ANALYZE starts and hangs in conn2.
    latch.Wait();
    std::this_thread::sleep_for(3s);
    ASSERT_OK(conn1.Execute("CREATE INDEX idx ON test(k)"));
    // TODO(#28915): Force shutdown of ts2 because ANALYZE hangs.
    ts2->Shutdown(SafeShutdown::kFalse);
}

TEST_F(PgConcurrentDDLAnalyzeTest, ConcurrentDDLAnalyzeMultiTable) {
  auto* ts1 = cluster_->tserver_daemons()[0];
  auto* ts2 = cluster_->tserver_daemons()[1];

  auto conn1 = ASSERT_RESULT(PGConnBuilder({
                                               .host = ts1->bind_host(),
                                               .port = ts1->ysql_port(),
                                           })
                                 .Connect());
  auto conn2 = ASSERT_RESULT(PGConnBuilder({
                                               .host = ts2->bind_host(),
                                               .port = ts2->ysql_port(),
                                           })
                                 .Connect());

  for (int i = 1; i <= 3; i++) {
    ASSERT_OK(conn1.Execute(
        "CREATE TABLE test" + std::to_string(i) +
        "(k SERIAL PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn1.Execute(
        "INSERT INTO test" + std::to_string(i) + "(v) (SELECT * FROM generate_series(1,10))"));
  }

  ASSERT_OK(conn1.Execute("SET yb_max_query_layer_retries=0; SET log_min_messages=DEBUG1"));
  ASSERT_OK(conn2.Execute("SET yb_max_query_layer_retries=0; SET log_min_messages=DEBUG1;"));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&thread_holder, &conn1]() -> void {
    ASSERT_OK(conn1.Execute("SET yb_use_internal_auto_analyze_service_conn=true"));
    while (!thread_holder.stop_flag()) {
      (void)conn1.Execute("ANALYZE test1, test2");
      ASSERT_OK(
          conn1.Execute("INSERT INTO test1 (v) VALUES (1); INSERT INTO test2 (v) VALUES (1); "));
    }
  });

  // A concurrent ANALYZE catalog version bump can legitimately cause a read restart on the DDL's
  // catalog version read; retry only that error since query layer retries are disabled.
  auto execute_ddl = [&conn2](const std::string& ddl) -> Status {
    for (int attempt = 1;; ++attempt) {
      auto s = conn2.Execute(ddl);
      if (s.ok() || attempt >= 10 ||
          s.message().ToBuffer().find("Restart read required") == std::string::npos) {
        return s;
      }
    }
  };
  for (int i = 1; i <= 20; i++) {
    ASSERT_OK(execute_ddl("ALTER TABLE test3 ADD COLUMN v1 INT"));
    ASSERT_OK(execute_ddl("ALTER TABLE test3 DROP COLUMN v1"));
  }

  thread_holder.Stop();
}

// Without respecting yb_fetch_size_limit and yb_fetch_row_limit, ANALYZEs in
// the test suite would fail.
class PgAnalyzeReadBufferLimitTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    // Set the read buffer memory limit low, but still high enough to successfully establish a
    // connection. The value must sit between the largest single message needed to open a
    // connection (the relcache preload, ~4.5MB) and the ~7.2MB ANALYZE payload each test below
    // generates; a connection cannot be established at all if it is under the former.
    options->extra_tserver_flags.push_back("--read_buffer_memory_limit=5000000");
    // The LISTEN/NOTIFY bootstrap's yb_system relcache preload (~4.4MB) can run concurrently with
    // the test's connect or ANALYZE, and together they exceed the limit, so one call is dropped.
    options->extra_master_flags.push_back("--ysql_yb_enable_listen_notify=false");
  }
};

// Without respecting yb_fetch_size_limit and yb_fetch_row_limit,
// a single PgPerformResponsePB is around 7.2 MB greater than the read buffer limit.
TEST_F(PgAnalyzeReadBufferLimitTest, AnalyzeWithBigResponse) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    ASSERT_OK(conn1.Execute("CREATE TABLE test (k INT PRIMARY KEY, v TEXT)"));
    // With the default batch size the setup INSERT sends ~2.5MB write requests; two in flight
    // exceed the 5MB read buffer limit. A rejected call gets no response, so the backend would
    // block on it until the RPC timeout.
    ASSERT_OK(conn1.Execute("SET ysql_session_max_batch_size = 512"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT s, repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    ASSERT_OK(conn1.Execute("RESET ysql_session_max_batch_size"));
    ASSERT_OK(conn1.Execute("ANALYZE test"));
}

// Without respecting yb_fetch_size_limit and yb_fetch_row_limit,
// a single PgPerformRequestPB is around 7.2 MB greater than the read buffer limit.
TEST_F(PgAnalyzeReadBufferLimitTest, AnalyzeWithBigRequest) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    ASSERT_OK(conn1.Execute("CREATE TABLE test (k TEXT PRIMARY KEY)"));
    // Two default-sized ~2.5MB write batches in flight exceed the 5MB read buffer limit.
    ASSERT_OK(conn1.Execute("SET ysql_session_max_batch_size = 512"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    ASSERT_OK(conn1.Execute("RESET ysql_session_max_batch_size"));
    ASSERT_OK(conn1.Execute("ANALYZE test"));
}

// TODO(#29783): This test is intended to test if size of ANALYZE sampling response containing
// sampled ybctids can be adjusted and fit into read buffer limit.
// Currently, the block-based sampling method doesn't have pagination, so we can potentially
// return a large sampling response.
TEST_F(PgAnalyzeReadBufferLimitTest, DISABLED_AnalyzeWithBigSamplingResponse) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    ASSERT_OK(conn1.Execute("CREATE TABLE test (k TEXT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    ASSERT_OK(conn1.Execute("ANALYZE test"));
}

// Without respecting yb_fetch_size_limit and yb_fetch_row_limit, ANALYZEs in
// the test suite would fail.
class PgAnalyzeRpcMessageSizeTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    // Around 5 MB
    options->extra_tserver_flags.push_back("--rpc_max_message_size=5000000");
  }
};

TEST_F(PgAnalyzeRpcMessageSizeTest, AnalyzeWithBigRequest) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    ASSERT_OK(conn1.Execute("CREATE TABLE test (k TEXT PRIMARY KEY)"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    ASSERT_OK(conn1.Execute("ANALYZE test"));
}

// TODO(#29783): This test is intended to test if size of ANALYZE sampling response containing
// sampled ybctids can be adjusted and fit into rpc message size.
// Currently, the block-based sampling method doesn't have pagination, so we can potentially
// return a large sampling response.
TEST_F(PgAnalyzeRpcMessageSizeTest, DISABLED_AnalyzeWithBigSamplingResponse) {
    auto* ts1 = cluster_->tserver_daemons()[0];
    auto conn1 = ASSERT_RESULT(PGConnBuilder({
      .host = ts1->bind_host(),
      .port = ts1->ysql_port(),
    }).Connect());
    ASSERT_OK(conn1.Execute("CREATE TABLE test (k TEXT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT repeat('abcdefg', 100) || '-' || s::TEXT "
                            "FROM generate_series(1, 10000) AS s"));
    ASSERT_OK(conn1.Execute("ANALYZE test"));
}

} // namespace pgwrapper
} // namespace yb
