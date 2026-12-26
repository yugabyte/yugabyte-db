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

#include <atomic>
#include <fstream>
#include <future>
#include <optional>

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/xcluster_types.h"

#include "yb/client/schema.h"
#include "yb/client/table.h"
#include "yb/client/xcluster_client.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/ddl_mode-test-util.h"

#include "yb/docdb/doc_vector_index.h"

#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/path_handlers_util.h"
#include "yb/integration-tests/xcluster/xcluster_ddl_replication_test_base.h"
#include "yb/integration-tests/xcluster/xcluster_test_base.h"
#include "yb/integration-tests/xcluster/xcluster_test_utils.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_replication.pb.h"
#include "yb/master/master_replication.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/xcluster/xcluster_manager.h"
#include "yb/master/xcluster/xcluster_source_manager.h"
#include "yb/master/xcluster/xcluster_status.h"

#include "yb/rocksdb/db.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_vector_indexes.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/xcluster_poller.h"
#include "yb/tserver/xcluster_poller_stats.h"

#include "yb/gutil/casts.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/debug.h"
#include "yb/util/flags.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_int32(cdc_parent_tablet_deletion_task_retry_secs);
DECLARE_int32(cdc_read_rpc_timeout_ms);
DECLARE_int32(cdc_state_checkpoint_update_interval_ms);
DECLARE_uint32(cdc_wal_retention_time_secs);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_pg_cron);
DECLARE_bool(enable_tablet_split_of_xcluster_replicated_tables);
DECLARE_int32(heartbeat_interval_ms);
DECLARE_uint64(master_ysql_operation_lease_ttl_ms);
DECLARE_uint32(replication_failure_delay_exponent);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(update_min_cdc_indices_interval_secs);
DECLARE_uint64(vector_index_initial_chunk_size);
DECLARE_uint64(vector_index_max_insert_tasks);
DECLARE_uint64(vector_index_task_size);
DECLARE_int32(xcluster_cleanup_tables_frequency_secs);
DECLARE_uint32(xcluster_consistent_wal_safe_time_frequency_ms);
DECLARE_int64(xcluster_ddl_queue_advisory_lock_key);
DECLARE_bool(xcluster_ddl_queue_enable_transactional_ddl);
DECLARE_int32(xcluster_ddl_queue_max_retries_per_ddl);
DECLARE_bool(xcluster_kill_ddl_queue_pg_connection_on_pause);
DECLARE_int32(xcluster_automatic_target_create_table_ddl_rpc_timeout_sec);
DECLARE_uint32(xcluster_ddl_tables_retention_secs);
DECLARE_uint32(xcluster_max_old_schema_versions);
DECLARE_uint32(xcluster_poller_task_delay_considered_stuck_secs);
DECLARE_bool(xcluster_safe_time_table_include_stream_id);
DECLARE_bool(xcluster_enable_index_backfill_replication);
DECLARE_bool(enforce_xcluster_guarded_lease);
DECLARE_uint32(xcluster_guarded_lease_duration_ms);
DECLARE_bool(xcluster_target_manual_override);
DECLARE_uint64(ysql_cdc_active_replication_slot_window_ms);
DECLARE_uint32(ysql_cluster_level_mutation_persist_interval_ms);
DECLARE_string(ysql_cron_database_name);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_auto_analyze_infra);
DECLARE_int32(ysql_ddl_post_processing_failed_verification_retry_secs);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_uint64(ysql_node_level_mutation_reporting_interval_ms);
DECLARE_uint32(ysql_oid_cache_prefetch_size);
DECLARE_string(ysql_pg_conf_csv);
DECLARE_string(ysql_sequence_cache_method);
DECLARE_int32(ysql_sequence_cache_minval);
DECLARE_bool(ysql_yb_enable_ddl_name_locks);
DECLARE_bool(ysql_yb_enable_pg_duckdb);
DECLARE_bool(ysql_yb_enable_update_reltuples_after_create_index);
DECLARE_int32(ysql_yb_major_version_upgrade_compatibility);
DECLARE_string(ysql_yb_test_block_index_phase);

DECLARE_bool(TEST_block_apply_intent);
DECLARE_int32(TEST_delay_at_start_of_schedule_post_tablet_create_tasks_ms);
DECLARE_bool(TEST_disable_tablet_deletion);
DECLARE_bool(TEST_fail_vector_index_backfill);
DECLARE_bool(TEST_fail_vector_reverse_mapping_repair);
DECLARE_bool(TEST_force_get_checkpoint_from_cdc_state);
DECLARE_int32(TEST_pause_at_start_of_setup_replication_group_ms);
DECLARE_bool(TEST_pause_vector_reverse_mapping_repair);
DECLARE_string(TEST_skip_async_insert_packed_schema_for_tablet_id);
DECLARE_bool(TEST_skip_oid_advance_on_restore);
DECLARE_int32(TEST_sleep_before_vector_index_backfill_seconds);
DECLARE_int32(TEST_slowdown_backfill_by_ms);
DECLARE_bool(TEST_tserver_disable_heartbeat);
DECLARE_bool(TEST_vector_index_exact);
DECLARE_bool(TEST_xcluster_block_first_poll);
DECLARE_bool(TEST_xcluster_ddl_queue_handler_cache_connection);
DECLARE_bool(TEST_xcluster_ddl_queue_handler_fail_at_end);
DECLARE_bool(TEST_xcluster_ddl_queue_handler_fail_at_start);
DECLARE_bool(TEST_xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump);
DECLARE_bool(TEST_xcluster_ddl_queue_handler_fail_ddl);
DECLARE_string(TEST_xcluster_ddl_queue_handler_fail_ddl_matching);
DECLARE_bool(TEST_xcluster_disable_delete_old_pollers);
DECLARE_bool(TEST_xcluster_fail_table_stream_checkpoint);
DECLARE_bool(TEST_xcluster_increment_logical_commit_time);
DECLARE_bool(ysql_yb_xcluster_invalid_index_ddl_check);
DECLARE_bool(TEST_xcluster_pause_wal_anchor_deletion);
DECLARE_int32(TEST_xcluster_producer_modify_sent_apply_safe_time_ms);
DECLARE_int32(TEST_xcluster_simulated_lag_ms);
DECLARE_string(TEST_xcluster_simulated_lag_tablet_filter);
DECLARE_bool(TEST_xcluster_wal_anchor_deletion_skip_marker_clear);
DECLARE_uint64(initial_seqno);

using namespace std::chrono_literals;

namespace yb {

const MonoDelta kTimeout = 60s * kTimeMultiplier;

class XClusterDDLReplicationTest : public XClusterDDLReplicationTestBase {
 public:
  void SetUp() override {
    TEST_SETUP_SUPER(XClusterDDLReplicationTestBase);
    // DDLs need to to be processed sequentially, so increase the timeout.
    propagation_timeout_ *= 2;
  }

  // Sets up RF1 clusters replicating table vec_test (id int, embedding vector(3)) of a single
  // tablet with ybhnsw index vec_test_idx, and returns the id of the producer tablet.
  Result<TabletId> SetUpSingleTabletVectorIndexTable() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
    auto params = XClusterDDLReplicationTestBase::kDefaultParams;
    params.replication_factor = 1;
    RETURN_NOT_OK(SetUpClusters(params));
    RETURN_NOT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
      auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
      return conn.Execute("CREATE EXTENSION vector");
    }));
    RETURN_NOT_OK(
        CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    RETURN_NOT_OK(CreateReplicationFromCheckpoint());
    RETURN_NOT_OK(producer_conn_->Execute(
        "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3)) SPLIT INTO 1 TABLETS"));
    RETURN_NOT_OK(producer_conn_->Execute(
        "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());

    auto producer_table = VERIFY_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "vec_test"));
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(
        producer_client()->GetTabletsFromTableId(producer_table.table_id(), 0, &tablets));
    SCHECK_EQ(tablets.size(), 1, IllegalState, "Unexpected number of producer tablets");
    return tablets[0].tablet_id();
  }

  // Issues SetUniverseReplicationEnabled directly so that the pause deadline can be controlled;
  // the master waits for the pause to finish using the RPC's client deadline.
  Status SetReplicationEnabled(bool is_enabled, MonoDelta timeout) {
    master::SetUniverseReplicationEnabledRequestPB req;
    master::SetUniverseReplicationEnabledResponsePB resp;
    req.set_replication_group_id(kReplicationGroupId.ToString());
    req.set_is_enabled(is_enabled);
    master::MasterReplicationProxy proxy(
        &consumer_client()->proxy_cache(),
        VERIFY_RESULT(consumer_cluster()->GetLeaderMiniMaster())->bound_rpc_addr());
    rpc::RpcController rpc;
    rpc.set_timeout(timeout);
    RETURN_NOT_OK(proxy.SetUniverseReplicationEnabled(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return Status::OK();
  }

  // Leaves the target tserver with no pollers and no remote clients while the source is dead.
  void KillSourceAndRestartTargetTServer() {
    // Fail each remote client creation attempt quickly instead of the default 30s.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_read_rpc_timeout_ms) = 2000 * kTimeMultiplier;

    producer_cluster()->StopSync();

    StringWaiterLogSink client_create_failed_log("Could not create source client");
    {
      TEST_SetThreadPrefixScoped prefix_se("C");
      ASSERT_OK(consumer_cluster()->mini_tablet_server(0)->Restart());
      ASSERT_OK(consumer_cluster()->mini_tablet_server(0)->WaitStarted());
    }
    ASSERT_OK(client_create_failed_log.WaitFor(kTimeout));
  }

  // Precondition: a bootstrap is not actually needed.
  // For example, the two databases might both be completely empty.
  // This is not the same as whether or not IsXClusterBootstrapRequired will return false.
  Status AddDatabaseToReplication(
      const NamespaceId& source_db_id, const NamespaceId& target_db_id) {
    auto source_xcluster_client = client::XClusterClient(*producer_client());
    RETURN_NOT_OK(source_xcluster_client.AddNamespaceToOutboundReplicationGroup(
        kReplicationGroupId, source_db_id));
    auto bootstrap_required =
        VERIFY_RESULT(IsXClusterBootstrapRequired(kReplicationGroupId, source_db_id));
    SCHECK(
        bootstrap_required, IllegalState, "Bootstrap should always be required for Automatic mode");

    return AddNamespaceToXClusterReplication(source_db_id, target_db_id);
  }

  void CheckIndexRebuild(const std::string& table, const std::string& index,
                         uint32_t prod_oid_before, uint32_t cons_oid_before) {
    auto prod_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
        &producer_cluster_, namespace_name, /*schema_name=*/"", table))));
    auto cons_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(GetYsqlTable(
        &consumer_cluster_, namespace_name, /*schema_name=*/"", table))));
    ASSERT_OK(VerifyWrittenRecords(prod_table, cons_table));

    // Make sure the index is actually being used.
    auto query = Format("SELECT COUNT(*) FROM $0 WHERE lower($1) = 'row_1'", table, kKeyColumnName);
    ASSERT_TRUE(ASSERT_RESULT(producer_conn_->HasIndexScan(query)));
    ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(query)));

    auto prod_oid_after = ASSERT_RESULT(producer_conn_->FetchRow<pgwrapper::PGOid>(
        Format("SELECT oid FROM pg_class WHERE relname = '$0'", index)));
    auto cons_oid_after = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
        Format("SELECT oid FROM pg_class WHERE relname = '$0'", index)));

    // Index's OID should change because the index gets dropped and rebuilt.
    ASSERT_NE(prod_oid_before, prod_oid_after);
    ASSERT_NE(cons_oid_before, cons_oid_after);
  }

  // Returns the number of table_names that exist under schema_name on the consumer.
  Result<int64_t> CountConsumerTables(
      const std::vector<std::string>& table_names, const std::string& schema_name = "public") {
    return consumer_conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM information_schema.tables "
        "WHERE table_name IN ($0) AND table_schema = '$1'",
        TableNamesSqlList(table_names), schema_name));
  }

  Result<int64_t> CountConsumerTableColumns(
      const std::vector<std::string>& table_names, const std::string& schema_name = "public") {
    return consumer_conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM information_schema.columns "
        "WHERE table_name IN ($0) AND table_schema = '$1'",
        TableNamesSqlList(table_names), schema_name));
  }

  std::string TableNamesSqlList(const std::vector<std::string>& table_names) {
    std::string in_clause;
    for (size_t i = 0; i < table_names.size(); ++i) {
      if (i > 0) in_clause += ",";
      in_clause += "'" + table_names[i] + "'";
    }
    return in_clause;
  }
};

// In automatic mode, sequences_data should have been created on both universe.
TEST_F(XClusterDDLReplicationTest, CheckSequenceDataTable) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(RunOnBothClusters([&](Cluster* cluster) -> Status {
    auto table_info = VERIFY_RESULT(cluster->mini_cluster_->GetLeaderMiniMaster())
                          ->catalog_manager_impl()
                          .GetTableInfo(kPgSequencesDataTableId);
    SCHECK_NOTNULL(table_info);
    return Status::OK();
  }));
}

// Object locking and transactional DDL are validated against each other in common_flags.cc,
// so a single parameter drives both. Concurrent DDL moves with them.
class XClusterDDLReplicationConcurrentDDLTest : public XClusterDDLReplicationTest,
                                                public ::testing::WithParamInterface<bool> {
 public:
  void SetUp() override {
    const auto object_locking = GetParam();
    ToggleDDLMode(/* use_legacy = */ !object_locking);
    XClusterDDLReplicationTest::SetUp();
  }
};

INSTANTIATE_TEST_CASE_P(
    ObjLockOff_ConcDDLOff, XClusterDDLReplicationConcurrentDDLTest, ::testing::Values(false));
INSTANTIATE_TEST_CASE_P(
    ObjLockOn_ConcDDLOn, XClusterDDLReplicationConcurrentDDLTest, ::testing::Values(true));

TEST_P(XClusterDDLReplicationConcurrentDDLTest, BasicSetupAlterTeardown) {
  ASSERT_OK(SetUpClustersAndReplication());

  auto source_xcluster_client = client::XClusterClient(*producer_client());
  const auto target_master_address = consumer_cluster()->GetMasterAddresses();

  // Ensure that tables are properly created with only one tablet each.
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name));

  // Alter replication to add a new database.
  const auto namespace_name2 = namespace_name + "2";
  auto [source_db2_id, target_db2_id] =
      ASSERT_RESULT(CreateDatabaseOnBothClusters(namespace_name2));
  // AddDatabaseToReplication precondition met because databases are empty
  ASSERT_OK(AddDatabaseToReplication(source_db2_id, target_db2_id));
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name2));

  // Alter replication to remove the new database.
  ASSERT_OK(source_xcluster_client.RemoveNamespaceFromOutboundReplicationGroup(
      kReplicationGroupId, source_db2_id, target_master_address));
  ASSERT_OK(VerifyDDLExtensionTablesDeletion(namespace_name2));
  // First namespace should not be affected.
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name));

  // Add the second database to replication again to test dropping everything.
  // AddDatabaseToReplication precondition met because databases are empty
  ASSERT_OK(AddDatabaseToReplication(source_db2_id, target_db2_id));
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name2));

  // Drop replication.
  ASSERT_OK(DeleteOutboundReplicationGroup());

  // Extension should no longer exist on either side.
  ASSERT_OK(VerifyDDLExtensionTablesDeletion(namespace_name));
  ASSERT_OK(VerifyDDLExtensionTablesDeletion(namespace_name2));
}

// Concurrent DDLs where the meaning of a name depends on commit order. The source resolves names
// when each statement runs, but the target replays the statement text in commit order, so a name
// can resolve differently (or not at all) on the target.
//
// The tests run in two modes:
// - kConcurrentDdl: DDLs do not lock names. Where the target breaks, the test documents the bug.
// - kConcurrentDdlWithNameLocks: the DDL that changes a name and the DDL that resolves it wait for
//   each other, so the commit order is one in which the text replays correctly.
enum class NameResolutionMode { kConcurrentDdl, kConcurrentDdlWithNameLocks };

class XClusterDDLReplicationConcurrentNameResolutionTest
    : public XClusterDDLReplicationTest,
      public ::testing::WithParamInterface<NameResolutionMode> {
 public:
  void SetUp() override {
    // DDL transaction blocks are needed so that session A can keep its DDL uncommitted.
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_ddl_name_locks) = NameLocks();
    XClusterDDLReplicationTest::SetUp();
  }

  void TearDown() override {
    // Close the sessions while the clusters are up: a backend drops its temp tables at exit.
    conn_a_.reset();
    conn_b_.reset();
    XClusterDDLReplicationTest::TearDown();
  }

 protected:
  // How long a DDL may run before it counts as waiting for the other session. A DDL that does not
  // wait has to finish within this time, also in slow builds.
  static inline const auto kBlockedDdlWait = 10s * kTimeMultiplier;

  struct InterleavedResult {
    // Whether session B was still running when session A committed.
    bool b_waited = false;
    Status a_status;
    Status b_status;
  };

  static bool NameLocks() { return GetParam() == NameResolutionMode::kConcurrentDdlWithNameLocks; }

  // Sets up replication, runs the statements on the source, waits for the target to catch up and
  // connects sessions A and B.
  Status SetUpWith(const std::vector<std::string>& setup_stmts) {
    RETURN_NOT_OK(SetUpClustersAndReplication());
    for (const auto& stmt : setup_stmts) {
      RETURN_NOT_OK(producer_conn_->Execute(stmt));
    }
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    return ConnectSessions(namespace_name);
  }

  // Connects sessions A and B to the source.
  Status ConnectSessions(const std::string& db) {
    conn_a_ = VERIFY_RESULT(producer_cluster_.ConnectToDB(db));
    conn_b_ = VERIFY_RESULT(producer_cluster_.ConnectToDB(db));
    return Status::OK();
  }

  // Session A runs a_stmts in an open transaction, session B then runs b_ddl, and finally session A
  // commits.
  InterleavedResult RunInterleavedRaw(
      const std::vector<std::string>& a_stmts, const std::string& b_ddl) {
    InterleavedResult result;
    result.a_status = conn_a_->Execute("BEGIN");
    for (const auto& stmt : a_stmts) {
      if (result.a_status.ok()) {
        result.a_status = conn_a_->Execute(stmt);
      }
    }
    if (!result.a_status.ok()) {
      return result;
    }
    auto b_future = std::async(std::launch::async, [&] { return conn_b_->Execute(b_ddl); });
    result.b_waited = b_future.wait_for(kBlockedDdlWait) == std::future_status::timeout;
    // No statuses here: an error quotes its statement, which the replay failure log sinks match.
    LOG(INFO) << "Session B " << (result.b_waited ? "waited for" : "did not wait for")
              << " session A";
    result.a_status = conn_a_->Execute("COMMIT");
    result.b_status = b_future.get();
    return result;
  }

  // Runs the two sessions interleaved. Expects session A to succeed, session B to wait for A if
  // and only if b_waits, and B to succeed, or to fail with b_error if that is not empty.
  Status RunInterleaved(
      const std::vector<std::string>& a_stmts, const std::string& b_ddl, bool b_waits,
      const std::string& b_error = "") {
    auto result = RunInterleavedRaw(a_stmts, b_ddl);
    RETURN_NOT_OK_PREPEND(result.a_status, "Session A failed");
    if (b_error.empty()) {
      RETURN_NOT_OK_PREPEND(result.b_status, "Session B failed");
    } else {
      SCHECK(!result.b_status.ok(), IllegalState, "Expected session B to fail");
      SCHECK_STR_CONTAINS(result.b_status.ToString(), b_error);
    }
    SCHECK_EQ(result.b_waited, b_waits, IllegalState, "Unexpected wait behavior of session B");
    return Status::OK();
  }

  // The message the target logs when it fails to replay the given DDL.
  static std::string ReplayFailure(const std::string& ddl) {
    return Format("Execute of '$0' failed", ddl);
  }

  // Without name locks, waits for the target to fail to replay a DDL, which stops DDL replication,
  // and returns false: there is nothing left for the caller to check. With name locks, waits for
  // the target to catch up, expects no such failure and returns true.
  Result<bool> ReplaysWithNameLocksOnly(StringWaiterLogSink& replay_error_log) {
    if (!NameLocks()) {
      RETURN_NOT_OK(replay_error_log.WaitFor(kTimeout));
      return false;
    }
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    SCHECK(!replay_error_log.IsEventOccurred(), IllegalState, "Unexpected replay failure");
    return true;
  }

  Result<std::string> Fetch(Cluster& cluster, const std::string& query) {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    return conn.FetchRow<std::string>(query);
  }

  // What the query returns on the source and on the target.
  Result<std::pair<std::string, std::string>> FetchBoth(const std::string& query) {
    auto source = VERIFY_RESULT(Fetch(producer_cluster_, query));
    auto target = VERIFY_RESULT(Fetch(consumer_cluster_, query));
    LOG(INFO) << query << ": source " << source << ", target " << target;
    return std::pair(std::move(source), std::move(target));
  }

  // Expects the query to return the given values on the source and on the target.
  Status VerifyOnBoth(
      const std::string& query, const std::string& source, const std::string& target) {
    const auto [source_value, target_value] = VERIFY_RESULT(FetchBoth(query));
    SCHECK_EQ(source_value, source, IllegalState, "On the source: " + query);
    SCHECK_EQ(target_value, target, IllegalState, "On the target: " + query);
    return Status::OK();
  }

  Status VerifyOnBoth(const std::string& query, const std::string& expected) {
    return VerifyOnBoth(query, expected, expected);
  }

  static std::string CountQuery(const std::string& from_and_where) {
    return "SELECT COUNT(*)::text FROM " + from_and_where;
  }

  Status VerifyCountOnBoth(const std::string& from_and_where, int64_t count) {
    return VerifyOnBoth(CountQuery(from_and_where), std::to_string(count));
  }

  // Selects "<schema>.<type>" of the given column, or "" if the table does not exist.
  static std::string ColumnTypeQuery(const std::string& table, const std::string& column) {
    return Format(
        "SELECT COALESCE((SELECT n.nspname || '.' || ty.typname FROM pg_attribute a "
        "JOIN pg_type ty ON ty.oid = a.atttypid "
        "JOIN pg_namespace n ON n.oid = ty.typnamespace "
        "WHERE a.attrelid = pg_catalog.to_regclass('$0') AND a.attname = '$1'), '')",
        table, column);
  }

  // Session A creates table t2 with a column of a user-defined type in an open transaction, while
  // session B renames or moves that type. Without name locks the target cannot replay CREATE
  // TABLE. With them session B waits and the column ends up with type type_after on both sides.
  void TestTypeChangeDuringCreateTable(
      const std::vector<std::string>& setup_stmts, const std::string& a_ddl,
      const std::string& b_ddl, const std::string& type_after) {
    ASSERT_OK(SetUpWith(setup_stmts));
    StringWaiterLogSink replay_error_log(ReplayFailure(a_ddl));
    ASSERT_OK(RunInterleaved({a_ddl}, b_ddl, NameLocks()));
    if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
      return;
    }
    ASSERT_OK(VerifyOnBoth(ColumnTypeQuery("public.t2", "c"), type_after));
  }

  // Session A renames index idx while session B runs add_constraint, which uses idx. B looks the
  // index up by name, so with name locks it waits for A and then fails as the target would. Without
  // them B finds the index by its old name. If B waits for A anyway, it commits after A, and the
  // target cannot replay it. Else the target replays B first, and the rename then renames the
  // constraint too, unlike on the source.
  void TestAddConstraintUsingIndexDuringRename(const std::string& add_constraint, bool b_waits) {
    ASSERT_OK(SetUpWith({"CREATE TABLE t (a int)", "CREATE UNIQUE INDEX idx ON t (a)"}));
    StringWaiterLogSink replay_error_log(ReplayFailure(add_constraint));
    ASSERT_OK(RunInterleaved(
        {"ALTER INDEX idx RENAME TO idx2"}, add_constraint, b_waits,
        /* b_error = */ NameLocks() ? "index \"idx\" does not exist" : ""));
    if (!NameLocks()) {
      if (b_waits) {
        ASSERT_OK(replay_error_log.WaitFor(kTimeout));
      }
      return;
    }
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 'idx2'", 1));
  }

  // Sessions A and B on the source.
  std::optional<pgwrapper::PGConn> conn_a_;
  std::optional<pgwrapper::PGConn> conn_b_;
};

INSTANTIATE_TEST_CASE_P(
    ConcDDLOn, XClusterDDLReplicationConcurrentNameResolutionTest,
    ::testing::Values(NameResolutionMode::kConcurrentDdl));
INSTANTIATE_TEST_CASE_P(
    ConcDDLOn_NameLocks, XClusterDDLReplicationConcurrentNameResolutionTest,
    ::testing::Values(NameResolutionMode::kConcurrentDdlWithNameLocks));

// #37843 (DB-26382), main repro: B renames a type that A's uncommitted CREATE TABLE already looked
// up by name. If B commits first, the target replays the rename before A's CREATE TABLE, and the
// old name no longer exists.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameTypeDuringCreateTable) {
  ASSERT_NO_FATALS(TestTypeChangeDuringCreateTable(
      {"CREATE TYPE ty AS ENUM ('a', 'b')"}, "CREATE TABLE t2 (k int PRIMARY KEY, c ty)",
      "ALTER TYPE ty RENAME TO ty2", "public.ty2"));
}

// #37843 (DB-26382): as above, but B moves the type to another schema.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, SetSchemaTypeDuringCreateTable) {
  ASSERT_NO_FATALS(TestTypeChangeDuringCreateTable(
      {"CREATE SCHEMA other", "CREATE TYPE ty AS ENUM ('a', 'b')"},
      "CREATE TABLE t2 (k int PRIMARY KEY, c ty)", "ALTER TYPE ty SET SCHEMA other", "other.ty"));
}

// #37843 (DB-26382): as above, but for a domain.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameDomainDuringCreateTable) {
  ASSERT_NO_FATALS(TestTypeChangeDuringCreateTable(
      {"CREATE DOMAIN dm AS int"}, "CREATE TABLE t2 (k int PRIMARY KEY, c dm)",
      "ALTER DOMAIN dm RENAME TO dm2", "public.dm2"));
}

// The reverse order of RenameTypeDuringCreateTable: the rename is the uncommitted DDL. Without name
// locks CREATE TABLE does not see the rename and commits first, which replays fine. With name
// locks CREATE TABLE waits for the rename, so it has to fail on the source as it would on the
// target.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateTableDuringRenameType) {
  ASSERT_OK(SetUpWith({"CREATE TYPE ty AS ENUM ('a', 'b')"}));
  ASSERT_OK(RunInterleaved(
      {"ALTER TYPE ty RENAME TO ty2"}, "CREATE TABLE t2 (k int PRIMARY KEY, c ty)", NameLocks(),
      /* b_error = */ NameLocks() ? "type \"ty\" does not exist" : ""));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(ColumnTypeQuery("public.t2", "c"), NameLocks() ? "" : "public.ty2"));
}

// #37843 (DB-26382), function variant: B renames a function that A's uncommitted CREATE VIEW calls.
// The rename locks the function and CREATE VIEW's dependency lock is on the same function, so B
// waits for A even without name locks.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameFunctionDuringCreateView) {
  ASSERT_OK(SetUpWith({"CREATE FUNCTION f() RETURNS int LANGUAGE sql AS 'SELECT 1'"}));
  const auto create_view = "CREATE VIEW v AS SELECT f() AS x";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_view));
  ASSERT_OK(RunInterleaved(
      {create_view}, "ALTER FUNCTION f() RENAME TO g", /* b_waits = */ true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_FALSE(replay_error_log.IsEventOccurred());
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 'v'", 1));
  ASSERT_OK(VerifyCountOnBoth("pg_proc WHERE proname = 'g'", 1));
}

// #37843 (DB-26382), function variant in the reverse order: the rename is the uncommitted DDL.
// CREATE VIEW resolves the old name and then waits for the rename. Without name locks it waits
// only on the function itself, goes on with the name it resolved before, and commits after the
// rename: the target cannot replay it. With name locks it waits before resolving the name, so it
// fails on the source as it would on the target.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateViewDuringRenameFunction) {
  ASSERT_OK(SetUpWith({"CREATE FUNCTION f() RETURNS int LANGUAGE sql AS 'SELECT 1'"}));
  const auto create_view = "CREATE VIEW v AS SELECT f() AS x";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_view));
  ASSERT_OK(RunInterleaved(
      {"ALTER FUNCTION f() RENAME TO g"}, create_view, /* b_waits = */ true,
      /* b_error = */ NameLocks() ? "function f() does not exist" : ""));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 'v'", 0));
  ASSERT_OK(VerifyCountOnBoth("pg_proc WHERE proname = 'g'", 1));
}

// #37843 (DB-26382), enum label variant: B renames an enum label that A's uncommitted CREATE TABLE
// uses in a column default. If B commits first, the target replays A with a label that no longer
// exists.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameEnumValueDuringCreateTable) {
  ASSERT_OK(SetUpWith({"CREATE TYPE ty AS ENUM ('a', 'b')"}));
  const auto create_table = "CREATE TABLE t2 (k int PRIMARY KEY, c ty DEFAULT 'a')";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_table));
  ASSERT_OK(RunInterleaved({create_table}, "ALTER TYPE ty RENAME VALUE 'a' TO 'z'", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyOnBoth(
      "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 't2'::regclass",
      "'z'::ty"));
}

// B creates a domain that shadows the one A's uncommitted CREATE TABLE found through search_path.
// If B commits first, the target replays B before A, so A's "dm" resolves to B's domain: the column
// type silently differs between source and target.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ShadowDomainDuringCreateTable) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA app", "CREATE SCHEMA lib", "CREATE DOMAIN lib.dm AS int"}));
  ASSERT_OK(conn_a_->Execute("SET search_path = app, lib"));
  ASSERT_OK(RunInterleaved({"CREATE TABLE t (c dm)"}, "CREATE DOMAIN app.dm AS text", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(
      ColumnTypeQuery("app.t", "c"), "lib.dm", NameLocks() ? "lib.dm" : "app.dm"));
  if (NameLocks()) {
    // B's domain made it to the target too.
    const auto app_dm = CountQuery("pg_type WHERE oid = pg_catalog.to_regtype('app.dm')");
    ASSERT_EQ(ASSERT_RESULT(Fetch(consumer_cluster_, app_dm)), "1");
  }
}

// The reverse order of ShadowDomainDuringCreateTable: A's uncommitted CREATE DOMAIN shadows the
// domain that B's CREATE TABLE finds through search_path. Without name locks B does not see A's
// domain and commits first, which replays fine. With name locks B waits for A, so B has to resolve
// the name again after the wait and pick A's domain, as the target will.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateTableDuringShadowDomain) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA app", "CREATE SCHEMA lib", "CREATE DOMAIN lib.dm AS int"}));
  ASSERT_OK(conn_b_->Execute("SET search_path = app, lib"));
  // Make B look the name up once before it has to wait, so that its caches hold the old answer.
  ASSERT_OK(conn_b_->Execute("CREATE TABLE warmup (c dm)"));
  ASSERT_OK(RunInterleaved({"CREATE DOMAIN app.dm AS text"}, "CREATE TABLE t (c dm)", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(ColumnTypeQuery("app.t", "c"), NameLocks() ? "app.dm" : "lib.dm"));
}

// B drops a type that A's uncommitted CREATE FUNCTION uses in its body. A function body creates no
// dependency, so only the name connects the two DDLs. If B commits first, the target replays the
// drop before CREATE FUNCTION, whose body then fails validation.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropTypeDuringCreateFunction) {
  ASSERT_OK(SetUpWith({"CREATE TYPE mood AS ENUM ('happy', 'sad')"}));
  StringWaiterLogSink replay_error_log("type \"mood\" does not exist");
  ASSERT_OK(RunInterleaved(
      {"CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS "
       "$$ DECLARE v mood; BEGIN v := 'sad'; END $$"},
      "DROP TYPE mood", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_proc WHERE proname = 'f'", 1));
  ASSERT_OK(VerifyCountOnBoth("pg_type WHERE typname = 'mood'", 0));
}

// As above, with a table that the body names in t.c%TYPE, which PL/pgSQL looks up by itself.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropTableDuringCreateFunction) {
  ASSERT_OK(SetUpWith({"CREATE TABLE t (c int)"}));
  const auto create_function =
      "CREATE FUNCTION f() RETURNS void LANGUAGE plpgsql AS "
      "$$ DECLARE v t.c%TYPE; BEGIN v := 1; END $$";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_function));
  ASSERT_OK(RunInterleaved({create_function}, "DROP TABLE t", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_proc WHERE proname = 'f'", 1));
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 't'", 0));
}

// B drops a type that A's uncommitted CREATE TABLE uses for a column. The dependency lock makes B
// wait for A in every mode. After the wait B has to see A's new dependency and fail; otherwise the
// table would be left with a column of a dropped type.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropTypeDuringCreateTable) {
  ASSERT_OK(SetUpWith({"CREATE TYPE ty AS ENUM ('a', 'b')"}));
  ASSERT_OK(RunInterleaved(
      {"CREATE TABLE t2 (k int PRIMARY KEY, c ty)"}, "DROP TYPE ty", /* b_waits = */ true,
      /* b_error = */ "other objects depend on it"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(ColumnTypeQuery("public.t2", "c"), "public.ty"));
}

// A's uncommitted ALTER TABLE ... RENAME takes away the name that B's CREATE VIEW reads from. B
// waits for A's lock on the table in every mode, and then has to notice that the name is gone.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateViewDuringRenameTable) {
  ASSERT_OK(SetUpWith({"CREATE TABLE t (k int PRIMARY KEY)"}));
  const auto create_view = "CREATE VIEW v AS SELECT * FROM t";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_view));
  ASSERT_OK(RunInterleaved(
      {"ALTER TABLE t RENAME TO t9"}, create_view, /* b_waits = */ true,
      /* b_error = */ "relation \"t\" does not exist"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_FALSE(replay_error_log.IsEventOccurred());
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 'v'", 0));
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 't9'", 1));
}

// Name locks must not make DDLs wait that only read the same name: two CREATE TABLEs that use the
// same type, function and enum label run concurrently in every mode.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ReadersDoNotWait) {
  ASSERT_OK(SetUpWith(
      {"CREATE TYPE ty AS ENUM ('a', 'b')",
       "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 1'"}));
  ASSERT_OK(RunInterleaved(
      {"CREATE TABLE a1 (k int PRIMARY KEY, c ty DEFAULT 'a', CHECK (f(k) > 0))"},
      "CREATE TABLE b1 (k int PRIMARY KEY, c ty DEFAULT 'a', CHECK (f(k) > 0))",
      /* b_waits = */ false));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  for (const auto* table : {"public.a1", "public.b1"}) {
    ASSERT_OK(VerifyOnBoth(ColumnTypeQuery(table, "c"), "public.ty"));
  }
}

// B drops a sequence that a column default in A's uncommitted CREATE TABLE reads. A finds it by
// name only, and under object locking recording the dependency locks no relation. So without name
// locks B neither waits nor sees the dependency, and the target cannot replay A. With name locks B
// waits, and then sees the dependency and fails.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropSequenceDuringCreateTable) {
  ASSERT_OK(SetUpWith({"CREATE SEQUENCE seq"}));
  const auto create_table = "CREATE TABLE t2 (k int PRIMARY KEY, c int DEFAULT nextval('seq'))";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_table));
  ASSERT_OK(RunInterleaved(
      {create_table}, "DROP SEQUENCE seq", NameLocks(),
      /* b_error = */ NameLocks() ? "other objects depend on it" : ""));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname IN ('t2', 'seq')", 2));
}

// #37859 (DB-26389), CREATE TABLE AS variant: B creates a table that shadows the one A's
// uncommitted CREATE TABLE AS reads through search_path. The query of CREATE TABLE AS is analyzed
// before the DDL itself starts, so this checks that its names are locked all the same.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ShadowTableDuringCreateTableAs) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA s", "CREATE SCHEMA x", "CREATE TABLE s.t (k int PRIMARY KEY)"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = x, s", "CREATE TABLE s.c AS SELECT * FROM t"},
      "CREATE TABLE x.t (k int PRIMARY KEY, extra text)", NameLocks()));
  if (!NameLocks()) {
    // The target replays the query against x.t, which has another column.
    return;
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_attribute WHERE attrelid = 's.c'::regclass AND attnum > 0", 1));
}

// #37842 (DB-26380), main repro: A's uncommitted CREATE INDEX calls f(k), which resolves to
// f(numeric). B creates f(int), a better match. If B commits first, the target replays A's text
// with B's overload: the index expression silently differs, while the index rows come from the
// source.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, AddOverloadDuringCreateIndex) {
  ASSERT_OK(SetUpWith(
      {"CREATE TABLE t (k int PRIMARY KEY, v int)",
       "INSERT INTO t SELECT g, g FROM generate_series(1, 20) g",
       "CREATE FUNCTION f(numeric) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 1'"}));
  ASSERT_OK(RunInterleaved(
      {"CREATE INDEX i ON t ((f(k)))"},
      "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 2'", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  const auto [source_def, target_def] =
      ASSERT_RESULT(FetchBoth("SELECT pg_get_indexdef('i'::regclass)"));
  ASSERT_STR_CONTAINS(source_def, "f((k)::numeric)");
  if (!NameLocks()) {
    ASSERT_STR_CONTAINS(target_def, "f(k)");
    return;
  }
  ASSERT_EQ(target_def, source_def);
}

// The reverse order of AddOverloadDuringCreateIndex: the better overload is the uncommitted DDL.
// Without name locks CREATE INDEX does not see it and commits first, which replays fine. With name
// locks CREATE INDEX waits for it, so it has to pick the new overload, as the target will.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateIndexDuringAddOverload) {
  ASSERT_OK(SetUpWith(
      {"CREATE TABLE t (k int PRIMARY KEY, v int)",
       "INSERT INTO t SELECT g, g FROM generate_series(1, 20) g",
       "CREATE FUNCTION f(numeric) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 1'"}));
  // Make B resolve the name once before it has to wait, so that its caches hold the old answer.
  ASSERT_OK(conn_b_->Execute("CREATE VIEW warmup AS SELECT f(k) FROM t"));
  ASSERT_OK(RunInterleaved(
      {"CREATE FUNCTION f(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 2'"},
      "CREATE INDEX NONCONCURRENTLY i ON t ((f(k)))", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  const auto [source_def, target_def] =
      ASSERT_RESULT(FetchBoth("SELECT pg_get_indexdef('i'::regclass)"));
  ASSERT_STR_CONTAINS(source_def, NameLocks() ? "f(k)" : "f((k)::numeric)");
  ASSERT_EQ(target_def, source_def);
}

// #37859 (DB-26389), main repro: after ShadowDomainDuringCreateTable's race the target column is
// bound to B's domain. A later DROP DOMAIN ... CASCADE of B's domain, which nothing uses on the
// source, then drops the column on the target only, and its data with it.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropShadowDomainCascade) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA s", "CREATE SCHEMA x", "CREATE DOMAIN s.dm AS int"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = x, s", "CREATE TABLE s.t2 (k int PRIMARY KEY, c dm, v int)"},
      "CREATE DOMAIN x.dm AS int", NameLocks()));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO s.t2 VALUES (1, 10, 100), (2, 20, 200)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->Execute("DROP DOMAIN x.dm CASCADE"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO s.t2 VALUES (3, 30, 300)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(VerifyOnBoth(
      CountQuery(
          "pg_attribute WHERE attrelid = 's.t2'::regclass AND attname = 'c' AND NOT attisdropped"),
      "1", NameLocks() ? "1" : "0"));
  if (NameLocks()) {
    ASSERT_OK(VerifyOnBoth("SELECT SUM(c)::text FROM s.t2", "60"));
  }
}

// #37859 (DB-26389), view variant: B creates a table that shadows the one A's uncommitted CREATE
// VIEW found through search_path. If B commits first, the view on the target reads B's table.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ShadowTableDuringCreateView) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA s", "CREATE SCHEMA x", "CREATE TABLE s.t (k int PRIMARY KEY)"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = x, s", "CREATE VIEW s.v AS SELECT * FROM t"},
      "CREATE TABLE x.t (k int PRIMARY KEY)", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // The schema of the table that view s.v reads.
  ASSERT_OK(VerifyOnBoth(
      "SELECT n.nspname FROM pg_rewrite r "
      "JOIN pg_depend d ON d.classid = 'pg_rewrite'::regclass AND d.objid = r.oid "
      "JOIN pg_class c ON d.refclassid = 'pg_class'::regclass AND c.oid = d.refobjid "
      "JOIN pg_namespace n ON n.oid = c.relnamespace "
      "WHERE r.ev_class = 's.v'::regclass AND c.relname = 't' LIMIT 1",
      "s", NameLocks() ? "s" : "x"));
}

// #39374 (DB-27055): A's uncommitted ALTER INDEX ... RENAME also renames the constraint that the
// index backs. B's DROP CONSTRAINT finds the constraint by its old name, waits for A's lock on the
// index and then drops the renamed constraint. The target replays the rename first, so the drop
// fails there. With name locks B waits before it looks the name up, and fails on the source too.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropConstraintDuringRenameIndex) {
  ASSERT_OK(SetUpWith(
      {"CREATE TABLE t (k int PRIMARY KEY, v int)",
       "ALTER TABLE t ADD CONSTRAINT t_v_uc UNIQUE (v)"}));
  const auto drop_constraint = "ALTER TABLE t DROP CONSTRAINT t_v_uc";
  StringWaiterLogSink replay_error_log(ReplayFailure(drop_constraint));
  ASSERT_OK(RunInterleaved(
      {"ALTER INDEX t_v_uc RENAME TO t_v_uc2"}, drop_constraint, /* b_waits = */ true,
      /* b_error = */ NameLocks() ? "constraint \"t_v_uc\"" : ""));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_constraint WHERE conname = 't_v_uc2'", 1));
}

// B creates the schema that is first in A's search_path, after A's uncommitted CREATE TABLE found
// no such schema and used the next one. If B commits first, the target replays CREATE SCHEMA first
// and then tries to create A's table in the new schema. With name locks A holds the schema name,
// so B waits. A resolves a name before, so that its search path is cached when the DDL starts:
// the DDL must lock the schema names of the path anyway.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateSchemaOfSearchPathDuringCreate) {
  ASSERT_OK(SetUpWith({}));
  ASSERT_OK(conn_a_->Execute("SET search_path = s, public"));
  ASSERT_RESULT(conn_a_->FetchRow<int64_t>("SELECT count(*) FROM pg_class"));
  const auto create_table = "CREATE TABLE t (k int PRIMARY KEY)";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_table));
  ASSERT_OK(RunInterleaved({create_table}, "CREATE SCHEMA s", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyOnBoth(
      "SELECT n.nspname FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
      "WHERE c.relname = 't'", "public"));
}

// The reverse order: A's uncommitted CREATE SCHEMA creates the schema that is first in B's
// search_path, which B has cached. B waits for A on the schema name, and must then compute its
// search path again and create t in s, as the target will.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateDuringCreateSchemaOfSearchPath) {
  if (!NameLocks()) {
    GTEST_SKIP() << "Needs name locks";
  }
  ASSERT_OK(SetUpWith({}));
  ASSERT_OK(conn_b_->Execute("SET search_path = s, public"));
  ASSERT_RESULT(conn_b_->FetchRow<int64_t>("SELECT count(*) FROM pg_class"));
  ASSERT_OK(RunInterleaved(
      {"CREATE SCHEMA s"}, "CREATE TABLE t (k int PRIMARY KEY)", /* b_waits = */ true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(
      "SELECT n.nspname FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
      "WHERE c.relname = 't'", "s"));
}

// B renames the schema of a type that A's uncommitted CREATE TABLE names. If B commits first, the
// target replays the rename first, and the schema in A's statement no longer exists. With name
// locks A holds the schema name, so B waits. A creates nothing in s: RenameSchema waits for a DDL
// that does, even without name locks.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameSchemaDuringCreateTable) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA s", "CREATE DOMAIN s.dm AS int"}));
  const auto create_table = "CREATE TABLE t (k int PRIMARY KEY, c s.dm)";
  StringWaiterLogSink replay_error_log(ReplayFailure(create_table));
  ASSERT_OK(RunInterleaved({create_table}, "ALTER SCHEMA s RENAME TO s2", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyOnBoth(ColumnTypeQuery("public.t", "c"), "s2.dm"));
}

// Both sessions create the same schema if it does not exist. With name locks B waits for A and
// then skips the creation, instead of failing.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateSameSchemaIfNotExists) {
  if (!NameLocks()) {
    GTEST_SKIP() << "Needs name locks";
  }
  ASSERT_OK(SetUpWith({}));
  const auto create_schema = "CREATE SCHEMA IF NOT EXISTS s";
  ASSERT_OK(RunInterleaved({create_schema}, create_schema, /* b_waits = */ true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_namespace WHERE nspname = 's'", 1));
}

// Both sessions run the same statement with a different schema first in search_path: each creates
// table t in its own schema from a shared template. The schema is part of a locked name, so
// neither waits for the other.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, SameNameInOtherSchema) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA s1", "CREATE SCHEMA s2", "CREATE TABLE tmpl (k int PRIMARY KEY, v text)"}));
  ASSERT_OK(conn_b_->Execute("SET search_path = s2, public"));
  const auto create_table = "CREATE TABLE t (LIKE tmpl INCLUDING ALL)";
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = s1, public", create_table}, create_table, /* b_waits = */ false));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth(
      "pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
      "WHERE c.relname = 't' AND n.nspname IN ('s1', 's2')", 2));
}

// B moves a type into a schema that comes earlier in A's search_path than the schema where A's
// uncommitted CREATE TABLE found a type of that name. If B commits first, the target replays the
// move first, and A's column gets B's type there. With name locks A holds the name in every
// schema of its search_path, so B waits.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, MoveTypeIntoEarlierPathSchema) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA a", "CREATE SCHEMA b", "CREATE SCHEMA c",
       "CREATE TYPE b.ty AS (x int)", "CREATE TYPE c.ty AS (y text)"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = a, b", "CREATE TABLE public.t2 (k int PRIMARY KEY, c ty)"},
      "ALTER TYPE c.ty SET SCHEMA a", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(
      ColumnTypeQuery("public.t2", "c"), "b.ty", NameLocks() ? "b.ty" : "a.ty"));
}

// B creates a function in a later schema of A's search_path that matches the call in A's
// uncommitted CREATE TABLE better than the function A found. If B commits first, the target
// resolves A's call to B's function. With name locks A holds the function name in every schema
// of its search_path, so B waits.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, BetterOverloadInLaterPathSchema) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA a", "CREATE SCHEMA b",
       "CREATE FUNCTION a.f(bigint) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT $1'"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = a, b",
       "CREATE TABLE public.t2 (k int PRIMARY KEY, c bigint DEFAULT f(1))"},
      "CREATE FUNCTION b.f(int) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT 2::bigint'",
      NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // The schema of the function that the default of public.t2.c calls.
  ASSERT_OK(VerifyOnBoth(
      "SELECT n.nspname FROM pg_attrdef ad "
      "JOIN pg_depend d ON d.classid = 'pg_attrdef'::regclass AND d.objid = ad.oid "
      "AND d.refclassid = 'pg_proc'::regclass "
      "JOIN pg_proc p ON p.oid = d.refobjid "
      "JOIN pg_namespace n ON n.oid = p.pronamespace "
      "WHERE ad.adrelid = 'public.t2'::regclass LIMIT 1",
      "a", NameLocks() ? "a" : "b"));
}

// B renames a function to the name that A's uncommitted CREATE VIEW calls, which makes it a better
// match for the call than the function A found. If B commits first, the target resolves the call
// to B's function. With name locks B locks the new name, so it waits. B's search_path finds a
// function of the old name in schema a first, so B locks the names in public only once it has
// found the function there.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameFunctionToBetterMatch) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA a", "CREATE FUNCTION a.f(text) RETURNS int LANGUAGE sql AS 'SELECT 3'",
       "CREATE FUNCTION g(bigint) RETURNS int LANGUAGE sql AS 'SELECT 1'",
       "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql AS 'SELECT 2'"}));
  ASSERT_OK(conn_b_->Execute("SET search_path = a, public"));
  ASSERT_OK(RunInterleaved(
      {"CREATE VIEW v AS SELECT g(1) AS x"}, "ALTER FUNCTION f(int) RENAME TO g", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth("SELECT x::text FROM v", "1", NameLocks() ? "1" : "2"));
}

// As above, for an aggregate, which ALTER AGGREGATE renames with other code than functions.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameAggregateToBetterMatch) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA a", "CREATE AGGREGATE a.agg(text) (SFUNC = textcat, STYPE = text)",
       "CREATE AGGREGATE agg2(bigint) (SFUNC = int8pl, STYPE = bigint)",
       "CREATE AGGREGATE agg(int) (SFUNC = int4larger, STYPE = int)"}));
  ASSERT_OK(conn_b_->Execute("SET search_path = a, public"));
  ASSERT_OK(RunInterleaved(
      {"CREATE VIEW v AS SELECT agg2(k) AS x FROM (VALUES (1), (2)) AS r(k)"},
      "ALTER AGGREGATE agg(int) RENAME TO agg2", NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // agg2(bigint) sums, agg(int) takes the maximum.
  ASSERT_OK(VerifyOnBoth("SELECT x::text FROM v", "3", NameLocks() ? "3" : "2"));
}

// Session B runs DROP TABLE IF EXISTS tmp while session A uses the name tmp. Round 1: A drops and
// creates a temp table tmp, as functions do, and B drops a tmp it does not have: neither locks the
// name exclusively. Rounds 2 and 3: B drops its own temp table, which shadows the tables of its
// search_path, while A creates public.tmp, and then while A comments on it: B locks no name in
// public. None of B's drops is replicated, and B never waits for A.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropTempTableIfExists) {
  ASSERT_OK(SetUpWith({}));
  const auto drop_tmp = "DROP TABLE IF EXISTS tmp";
  const auto create_temp_tmp = "CREATE TEMP TABLE tmp (k int)";
  ASSERT_OK(RunInterleaved({drop_tmp, create_temp_tmp}, drop_tmp, /* b_waits = */ false));
  for (const char* a_stmt :
       {"CREATE TABLE public.tmp (k int)", "COMMENT ON TABLE public.tmp IS 'x'"}) {
    ASSERT_OK(conn_b_->Execute(create_temp_tmp));
    ASSERT_OK(RunInterleaved({a_stmt}, drop_tmp, /* b_waits = */ false));
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth(
      "pg_class WHERE relname = 'tmp' AND relnamespace = 'public'::regnamespace", 1));
}

// Session B runs DROP TABLE p1 with search_path a, public. It first waits for A, which drops a.p1,
// and then finds public.p1, a partition that C detaches. B waits for C after it has read p1, so it
// has to see that p1 is no longer a partition: it must not look for the parent.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropTableDuringDetachPartition) {
  ASSERT_OK(SetUpWith(
      {"CREATE SCHEMA a", "CREATE TABLE a.p1 (k int)",
       "CREATE TABLE p (k int) PARTITION BY RANGE (k)",
       "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)"}));
  auto conn_c = ASSERT_RESULT(producer_cluster_.ConnectToDB(namespace_name));
  ASSERT_OK(conn_b_->Execute("SET search_path = a, public"));
  ASSERT_OK(conn_a_->Execute("BEGIN"));
  ASSERT_OK(conn_a_->Execute("DROP TABLE a.p1"));
  ASSERT_OK(conn_c.Execute("BEGIN"));
  ASSERT_OK(conn_c.Execute("ALTER TABLE p DETACH PARTITION p1"));
  auto b_future = std::async(std::launch::async, [&] { return conn_b_->Execute("DROP TABLE p1"); });
  const bool b_waited_for_a = b_future.wait_for(kBlockedDdlWait) == std::future_status::timeout;
  const auto a_status = conn_a_->Execute("COMMIT");
  const bool b_waited_for_c = b_future.wait_for(kBlockedDdlWait) == std::future_status::timeout;
  const auto c_status = conn_c.Execute("COMMIT");
  ASSERT_OK(b_future.get());
  ASSERT_OK(a_status);
  ASSERT_OK(c_status);
  ASSERT_TRUE(b_waited_for_a);
  ASSERT_TRUE(b_waited_for_c);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 'p1'", 0));
}

// B creates table t with a serial column while A drops t and with it the sequence t_id_seq. B has
// to wait for A before it names its sequence: else it picks t_id_seq1, and the target, which
// replays A first, picks t_id_seq and cannot replay B.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateSerialTableDuringDropTable) {
  ASSERT_OK(SetUpWith({"CREATE TABLE t (id serial)"}));
  ASSERT_OK(RunInterleaved(
      {"DROP TABLE t"}, "CREATE TABLE t (id serial)", NameLocks(),
      /* b_error = */ NameLocks() ? "" : "already exists"));
  if (!NameLocks()) {
    return;
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth("SELECT pg_get_serial_sequence('t', 'id')", "public.t_id_seq"));
}

// A constraint of another name renames the index, so B waits for A on the index itself too.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, AddConstraintUsingIndexDuringRename) {
  ASSERT_NO_FATALS(TestAddConstraintUsingIndexDuringRename(
      "ALTER TABLE t ADD CONSTRAINT c UNIQUE USING INDEX idx", /* b_waits = */ true));
}

TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest,
       AddUnnamedConstraintUsingIndexDuringRename) {
  ASSERT_NO_FATALS(TestAddConstraintUsingIndexDuringRename(
      "ALTER TABLE t ADD UNIQUE USING INDEX idx", NameLocks()));
}

// A renames table foo to bar, and with it its array type _foo to _bar, while B creates a type named
// _foo: a row type, or one of each kind that CREATE TYPE and CREATE DOMAIN make. B moves an array
// type with the name out of the way, so it has to look the name up again after it waited for A: it
// must not rename _bar. Each case runs in a schema of its own.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateTypeDuringRenameOfArrayOwner) {
  ASSERT_OK(SetUpWith({}));
  const std::vector<std::string> b_ddls = {
      "CREATE TABLE $0._foo (y int)",
      "CREATE TYPE $0._foo AS (y int)",
      "CREATE TYPE $0._foo",
      "CREATE TYPE $0._foo AS ENUM ('a')",
      "CREATE DOMAIN $0._foo AS int",
      "CREATE TYPE $0._foo AS RANGE (subtype = int4)",
      "CREATE TYPE $0.r AS RANGE (subtype = int4, multirange_type_name = $0._foo)"};
  for (size_t i = 0; i < b_ddls.size(); ++i) {
    const auto schema = Format("s$0", i);
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE SCHEMA $0", schema));
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0.foo (x int)", schema));
    auto result = RunInterleavedRaw(
        {Format("ALTER TABLE $0.foo RENAME TO bar", schema)}, Format(b_ddls[i], schema));
    ASSERT_OK(result.a_status);
    LOG(INFO) << "Session B: " << result.b_status;
    if (NameLocks()) {
      ASSERT_TRUE(result.b_waited);
      ASSERT_OK(result.b_status);
    }
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }
  ASSERT_OK(VerifyCountOnBoth("pg_type WHERE typname = '_bar'", std::ssize(b_ddls)));
}

// A creates table t while B runs CREATE TABLE IF NOT EXISTS t. B waits for A on the name and then
// has to find t and skip, instead of failing with "already exists".
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateTableIfNotExistsDuringCreate) {
  if (!NameLocks()) {
    GTEST_SKIP() << "Needs name locks";
  }
  ASSERT_OK(SetUpWith({}));
  ASSERT_OK(RunInterleaved(
      {"CREATE TABLE t (k int)"}, "CREATE TABLE IF NOT EXISTS t (k serial)", /* b_waits = */ true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relnamespace = 'public'::regnamespace", 1));
}

// A's uncommitted ALTER TABLE finds table t in the first schema of its search_path. B creates a
// table of that name in a later schema, which cannot change what t resolves to for A, so B does
// not wait.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateSameNameLaterInPath) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA s", "CREATE TABLE s.t (k int PRIMARY KEY)"}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = s, public", "ALTER TABLE t ADD COLUMN v int"},
      "CREATE TABLE public.t (k int PRIMARY KEY)", /* b_waits = */ false));
}

// Both sessions run DROP TABLE IF EXISTS t and CREATE TABLE t in a transaction block, a common
// shape of migration scripts, while t exists. B's DROP has to wait for A. It must do so before it
// looks the name up: if it held a shared lock on the name while waiting, A's CREATE would wait for
// B in turn. If t did not exist, neither DROP would lock it exclusively, and the deadlock detector
// would fail one of the scripts (see YbGuessNamespace).
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, DropAndRecreateInBothSessions) {
  ASSERT_OK(SetUpWith({"CREATE TABLE t (k int PRIMARY KEY)"}));
  const auto drop_table = "DROP TABLE IF EXISTS t";
  const auto create_table = "CREATE TABLE t (k int PRIMARY KEY)";
  ASSERT_OK(conn_a_->Execute("BEGIN"));
  ASSERT_OK(conn_a_->Execute(drop_table));
  auto b_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn_b_->Execute("BEGIN"));
    RETURN_NOT_OK(conn_b_->Execute(drop_table));
    RETURN_NOT_OK(conn_b_->Execute(create_table));
    return conn_b_->Execute("COMMIT");
  });
  ASSERT_EQ(b_future.wait_for(kBlockedDdlWait), std::future_status::timeout);
  ASSERT_OK(conn_a_->Execute(create_table));
  ASSERT_OK(conn_a_->Execute("COMMIT"));
  ASSERT_OK(b_future.get());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 't'", 1));
}

// A renames an operator family while B creates an operator class of the family's old name. With
// no FAMILY clause, the class goes into the family of the same name, or else into a new family of
// that name. B waits for A either way, as it records a dependency on the family it found. Without
// name locks B finds the family before A renames it, so on the source B's class ends up in fam2,
// while the target, which replays B after A, creates a new family fam for it. With name locks B
// looks for the family after A commits.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateOpClassDuringRenameOpFamily) {
  ASSERT_OK(SetUpWith({"CREATE OPERATOR FAMILY fam USING lsm"}));
  ASSERT_OK(RunInterleaved(
      {"ALTER OPERATOR FAMILY fam USING lsm RENAME TO fam2"},
      "CREATE OPERATOR CLASS fam FOR TYPE int4 USING lsm AS OPERATOR 1 <, OPERATOR 2 <=, "
      "OPERATOR 3 =, OPERATOR 4 >=, OPERATOR 5 >, FUNCTION 1 btint4cmp(int4, int4)",
      /* b_waits = */ true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(
      "SELECT f.opfname FROM pg_opclass c JOIN pg_opfamily f ON f.oid = c.opcfamily "
      "WHERE c.opcname = 'fam'",
      NameLocks() ? "fam" : "fam2", "fam"));
}

// B creates a collation in a schema that comes earlier in A's search_path than the schema where
// A's uncommitted CREATE TABLE found a collation of that name. If B commits first, the target
// resolves A's COLLATE clause to B's collation. With name locks B waits.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ShadowCollationDuringCreateTable) {
  const auto create_collation = "CREATE COLLATION $0.coll (lc_collate = 'C', lc_ctype = 'C')";
  ASSERT_OK(SetUpWith({"CREATE SCHEMA a", "CREATE SCHEMA b", Format(create_collation, "b")}));
  ASSERT_OK(RunInterleaved(
      {"SET LOCAL search_path = a, b",
       "CREATE TABLE public.t2 (k int PRIMARY KEY, c text COLLATE coll)"},
      Format(create_collation, "a"), NameLocks()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyOnBoth(
      "SELECT n.nspname FROM pg_attribute a JOIN pg_collation co ON co.oid = a.attcollation "
      "JOIN pg_namespace n ON n.oid = co.collnamespace "
      "WHERE a.attrelid = 'public.t2'::regclass AND a.attname = 'c'",
      "b", NameLocks() ? "b" : "a"));
}

// B renames an index, and with it the constraint that the index backs, while A's uncommitted
// COMMENT names that constraint. Nothing else conflicts: A locks the table, B the index. If B
// commits first, the target replays the rename first, and the constraint in A's statement no
// longer exists. With name locks A holds the constraint name, so B waits.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameIndexDuringCommentOnConstraint) {
  ASSERT_OK(SetUpWith(
      {"CREATE TABLE t (k int PRIMARY KEY, v int)",
       "ALTER TABLE t ADD CONSTRAINT t_v_uc UNIQUE (v)"}));
  const auto comment = "COMMENT ON CONSTRAINT t_v_uc ON t IS 'unique v'";
  StringWaiterLogSink replay_error_log(ReplayFailure(comment));
  ASSERT_OK(RunInterleaved({comment}, "ALTER INDEX t_v_uc RENAME TO t_v_uc2", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyOnBoth(
      "SELECT obj_description(oid, 'pg_constraint') FROM pg_constraint WHERE conname = 't_v_uc2'",
      "unique v"));
}

// As above, with A naming the constraint in ON CONFLICT ON CONSTRAINT, in the body of a function
// that CREATE FUNCTION checks.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, RenameIndexDuringCreateFunction) {
  ASSERT_OK(SetUpWith(
      {"CREATE TABLE t (k int PRIMARY KEY, v int)",
       "ALTER TABLE t ADD CONSTRAINT t_v_uc UNIQUE (v)"}));
  StringWaiterLogSink replay_error_log("constraint \"t_v_uc\" for table \"t\" does not exist");
  ASSERT_OK(RunInterleaved(
      {"CREATE FUNCTION up(int) RETURNS void LANGUAGE sql AS "
       "'INSERT INTO t VALUES ($1, $1) ON CONFLICT ON CONSTRAINT t_v_uc DO NOTHING'"},
      "ALTER INDEX t_v_uc RENAME TO t_v_uc2", NameLocks()));
  if (!ASSERT_RESULT(ReplaysWithNameLocksOnly(replay_error_log))) {
    return;
  }
  ASSERT_OK(VerifyCountOnBoth("pg_proc WHERE proname = 'up'", 1));
  ASSERT_OK(VerifyCountOnBoth("pg_class WHERE relname = 't_v_uc2'", 1));
}

// A's uncommitted CREATE INDEX IF NOT EXISTS finds that the index exists and does nothing. It
// must not keep other DDLs from using the index.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, ExistingIndexIfNotExists) {
  ASSERT_OK(SetUpWith({"CREATE TABLE t (k int PRIMARY KEY, v int)", "CREATE INDEX i ON t (v)"}));
  ASSERT_OK(RunInterleaved(
      {"CREATE INDEX IF NOT EXISTS i ON t (v)"}, "COMMENT ON INDEX i IS 'x'",
      /* b_waits = */ false));
}

// B's CREATE SCHEMA IF NOT EXISTS finds the schema that A's uncommitted DROP SCHEMA removes, and
// does nothing. A no-op is not replicated, so it takes no name lock and does not wait. A shared
// lock would let two such statements deadlock: after the drop both would upgrade it.
TEST_P(XClusterDDLReplicationConcurrentNameResolutionTest, CreateSchemaIfNotExistsDuringDrop) {
  ASSERT_OK(SetUpWith({"CREATE SCHEMA s"}));
  ASSERT_OK(RunInterleaved(
      {"DROP SCHEMA s"}, "CREATE SCHEMA IF NOT EXISTS s", /* b_waits = */ false));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyCountOnBoth("pg_namespace WHERE nspname = 's'", 0));
}

TEST_F(XClusterDDLReplicationTest, BasicTestWithMultipleDatabases) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Create a new empty database and add it to replication.
  const auto namespace_name2 = namespace_name + "2";
  auto [source_db2_id, target_db2_id] =
      ASSERT_RESULT(CreateDatabaseOnBothClusters(namespace_name2));
  ASSERT_OK(AddDatabaseToReplication(source_db2_id, target_db2_id));
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name2));

  // Create a table in each database and insert some data.
  for (auto db_name : {namespace_name, namespace_name2}) {
    auto pconn = ASSERT_RESULT(producer_cluster_.ConnectToDB(db_name));
    ASSERT_OK(pconn.Execute("CREATE TABLE tbl(key int)"));
    ASSERT_OK(pconn.Execute("INSERT INTO tbl SELECT i FROM generate_series(1, 100) as i"));
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow({namespace_name, namespace_name2}));
  for (auto db_name : {namespace_name, namespace_name2}) {
    ASSERT_OK(VerifyWrittenRecords({"tbl"}, db_name));
  }

  // Simple alter on the table.
  for (auto db_name : {namespace_name, namespace_name2}) {
    auto pconn = ASSERT_RESULT(producer_cluster_.ConnectToDB(db_name));
    ASSERT_OK(pconn.Execute("ALTER TABLE tbl ADD COLUMN a int"));
    ASSERT_OK(pconn.Execute("INSERT INTO tbl SELECT i FROM generate_series(101, 200) as i"));
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow({namespace_name, namespace_name2}));
  for (auto db_name : {namespace_name, namespace_name2}) {
    ASSERT_OK(VerifyWrittenRecords({"tbl"}, db_name));
  }
}

TEST_F(XClusterDDLReplicationTest, CheckpointMultipleDatabases) {
  ASSERT_OK(SetUpClusters());

  std::vector<NamespaceName> namespaces{namespace_name};
  // More DBs than cores, but capped: too many concurrent DDLs overflow the TS service queue.
  const int num_dbs = std::min(base::NumCPUs() * 2, 64);
  for (int i = 0; i < num_dbs; i++) {
    auto name = Format("db_$0", i);
    ASSERT_OK(CreateDatabase(&producer_cluster_, name, false));
    auto conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(name));
    ASSERT_OK(conn.Execute("CREATE TABLE tbl2(a int)"));
    namespaces.push_back(name);
  }

  google::SetVLOGLevel("catalog_manager", 2);
  google::SetVLOGLevel("async_rpc_tests", 1);
  google::SetVLOGLevel("async_rpc_tests_base", 4);
  ASSERT_OK(CheckpointReplicationGroupOnNamespaces(namespaces));
}

TEST_F(
    XClusterDDLReplicationTest, ConcurrentCreateTablesWithMultipleDatabasesInSameReplicationGroup) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Create an extra database and add both databases to replication.
  const auto namespace_name2 = namespace_name + "2";
  auto [source_db2_id, target_db2_id] =
      ASSERT_RESULT(CreateDatabaseOnBothClusters(namespace_name2));
  ASSERT_OK(AddDatabaseToReplication(source_db2_id, target_db2_id));

  // Pause replication so we can queue up concurrent create table commands.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  // Create a table with a unique constraint in each database.
  // This will create a table plus an index in each db, which will require two alter replication
  // requests per command.
  const auto kTableName = "tbl_with_unique";
  for (auto db_name : {namespace_name, namespace_name2}) {
    auto pconn = ASSERT_RESULT(producer_cluster_.ConnectToDB(db_name));
    ASSERT_OK(
        pconn.ExecuteFormat("CREATE TABLE $0(key int PRIMARY KEY, value int unique)", kTableName));
  }

  // Add a 10s delay to setup creation. This will cause the two table creates to collide, as they
  // will both attempt to alter the same replication group.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_at_start_of_setup_replication_group_ms) = 10000;

  // Resume replication, ensure that we don't get stuck.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));
  ASSERT_OK(
      WaitForSafeTimeToAdvanceToNow(std::vector<NamespaceName>{namespace_name, namespace_name2}));

  // Verify replication is working.
  for (auto db_name : {namespace_name, namespace_name2}) {
    auto pconn = ASSERT_RESULT(producer_cluster_.ConnectToDB(db_name));
    ASSERT_OK(pconn.ExecuteFormat(
        "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", kTableName));
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}, namespace_name));
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}, namespace_name2));
}

TEST_F(XClusterDDLReplicationTest, YB_DISABLE_TEST_ON_MACOS(SurviveRestarts)) {
  ASSERT_OK(SetUpClustersAndReplication());

  {
    TEST_SetThreadPrefixScoped prefix_se("NP");
    ASSERT_OK(producer_cluster_.mini_cluster_.get()->RestartSync());
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  {
    TEST_SetThreadPrefixScoped prefix_se("NC");
    ASSERT_OK(consumer_cluster_.mini_cluster_.get()->RestartSync());
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  {
    TEST_SetThreadPrefixScoped prefix_se("NNP");
    ASSERT_OK(producer_cluster_.mini_cluster_.get()->RestartSync());
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
}

TEST_F(XClusterDDLReplicationTest, ExtensionRoleUpdating) {
  ASSERT_OK(SetUpClusters());
  auto& catalog_manager =
      ASSERT_RESULT(producer_cluster_.mini_cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  auto* xcluster_manager = catalog_manager.GetXClusterManagerImpl();
  const auto namespace_id =
      ASSERT_RESULT(XClusterTestUtils::GetNamespaceId(*producer_client(), namespace_name));
  auto* tserver = producer_cluster_.mini_cluster_->mini_tablet_server(0);
  auto& xcluster_context = tserver->server()->GetXClusterContext();

  // We expect role NOT_AUTOMATIC_MODE here since no replication is set up yet.
  EXPECT_EQ(
      xcluster_context.GetXClusterRole(namespace_id),
      XClusterNamespaceInfoPB_XClusterRole_NOT_AUTOMATIC_MODE);

  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  // Bootstrap here would have no effect because the database is empty so we skip it for the test.
  ASSERT_OK(CreateReplicationFromCheckpoint());

  // The producer should have role AUTOMATIC_SOURCE after automatic mode replication is set up.
  // We should see this both at the TServer's xcluster_context and on the existing Postgres backend.
  {
    EXPECT_EQ(
        xcluster_context.GetXClusterRole(namespace_id),
        XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_SOURCE);
    std::string current_role =
        ASSERT_RESULT(producer_conn_->FetchRowAsString(
            "SELECT yb_xcluster_ddl_replication.get_replication_role()"));
    EXPECT_EQ(current_role, "source");
  }

  // Manually change the role to AUTOMATIC_TARGET and verify the change is seen.
  ASSERT_OK(xcluster_manager->SetXClusterRole(
      catalog_manager.GetLeaderEpochInternal(), namespace_id,
      XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_TARGET));
  // TODO(mlillibridge): replace with a call to wait for heartbeats once that call is available.
  std::this_thread::sleep_for(30s);
  {
    EXPECT_EQ(
        xcluster_context.GetXClusterRole(namespace_id),
        XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_TARGET);
    std::string current_role =
        ASSERT_RESULT(producer_conn_->FetchRowAsString(
            "SELECT yb_xcluster_ddl_replication.get_replication_role()"));
    EXPECT_EQ(current_role, "target");
  }

  ASSERT_OK(DeleteOutboundReplicationGroup());
  // TODO(mlillibridge): modify DeleteOutboundReplicationGroup() with a call to wait for heartbeats
  // once that call is available.
  std::this_thread::sleep_for(30s);

  // After replication is dropped, we should be back to role NOT_AUTOMATIC_MODE.
  EXPECT_EQ(
      xcluster_context.GetXClusterRole(namespace_id),
      XClusterNamespaceInfoPB_XClusterRole_NOT_AUTOMATIC_MODE);
}

TEST_F(XClusterDDLReplicationTest, GuardedLeaseExpiration) {
  const auto kLeaseDuration = 20s;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) =
      narrow_cast<uint32_t>(MonoDelta(kLeaseDuration).ToMilliseconds());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enforce_xcluster_guarded_lease) = true;

  ASSERT_OK(SetUpClustersAndReplication());
  const auto namespace_id =
      ASSERT_RESULT(XClusterTestUtils::GetNamespaceId(*producer_client(), namespace_name));
  auto* tserver = producer_cluster_.mini_cluster_->mini_tablet_server(0);
  auto& xcluster_context = tserver->server()->GetXClusterContext();

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return xcluster_context.GetXClusterRole(namespace_id) ==
               XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_SOURCE;
      },
      kLeaseDuration, "Wait for role to initially switch to AUTOMATIC_SOURCE"));

  // Now stop heartbeats and measure how long the lease lasts.  The lease came from the last
  // heartbeat sent before this point, at most one heartbeat interval ago, and a lease is anchored
  // to its heartbeat's send time.  So the role should become unavailable between
  // kLeaseDuration - heartbeat interval and kLeaseDuration from now, give or take slack for
  // polling, scheduling, and heartbeat timing jitter.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
  const auto heartbeats_stopped = MonoTime::Now();
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return xcluster_context.GetXClusterRole(namespace_id) ==
               XClusterNamespaceInfoPB_XClusterRole_UNAVAILABLE;
      },
      kLeaseDuration * 2, "Wait for the lease to expire", /*initial_delay=*/100ms,
      /*delay_multiplier=*/1.0, /*max_delay=*/100ms));
  const auto lease_lasted = MonoTime::Now() - heartbeats_stopped;
  const auto heartbeat_interval = FLAGS_heartbeat_interval_ms * 1ms;
  const auto slack = 2s * kTimeMultiplier;
  EXPECT_GE(lease_lasted, MonoDelta(kLeaseDuration - heartbeat_interval - slack));
  EXPECT_LE(lease_lasted, MonoDelta(kLeaseDuration + slack));

  // When we resume heartbeats, we should get the role back.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return xcluster_context.GetXClusterRole(namespace_id) ==
               XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_SOURCE;
      },
      3s * kTimeMultiplier, "Wait for role to return to AUTOMATIC_SOURCE"));
}

TEST_F(XClusterDDLReplicationTest, TestExtensionDeletionWithMultipleReplicationGroups) {
  const xcluster::ReplicationGroupId kReplicationGroupId2("ReplicationGroup2");
  ASSERT_OK(SetUpClustersAndCheckpointReplicationGroup());
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name, /*only_source=*/true));
  ASSERT_OK(
      CheckpointReplicationGroup(kReplicationGroupId2, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name, /*only_source=*/true));

  auto source_xcluster_client = client::XClusterClient(*producer_client());
  ASSERT_OK(source_xcluster_client.DeleteOutboundReplicationGroup(
      kReplicationGroupId, /*target_master_address*/ {}));
  ASSERT_OK(VerifyDDLExtensionTablesCreation(namespace_name, /*only_source=*/true));

  ASSERT_OK(source_xcluster_client.DeleteOutboundReplicationGroup(
      kReplicationGroupId2, /*target_master_address*/ {}));
  ASSERT_OK(VerifyDDLExtensionTablesDeletion(namespace_name, /*only_source=*/true));
}

TEST_F(XClusterDDLReplicationTest, DisableSplitting) {
  // Ensure that splitting of xCluster DDL Replication tables is disabled on both sides.
  ASSERT_OK(SetUpClustersAndReplication());

  for (auto* cluster : {&producer_cluster_, &consumer_cluster_}) {
    for (const auto& table : {xcluster::kDDLQueueTableName, xcluster::kDDLReplicatedTableName}) {
      auto yb_table_name = ASSERT_RESULT(
          GetYsqlTable(cluster, namespace_name, xcluster::kDDLQueuePgSchemaName, table));

      google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
      ASSERT_OK(cluster->client_->GetTabletsFromTableId(yb_table_name.table_id(), 1, &tablets));

      auto res = CallAdmin(cluster->mini_cluster_.get(), "split_tablet", tablets[0].tablet_id());
      ASSERT_NOK(res);
      ASSERT_TRUE(res.status().message().Contains(
          "Tablet splitting is not supported for xCluster DDL Replication tables"));
    }
  }
}

TEST_F(XClusterDDLReplicationTest, DDLReplicationTablesNotColocated) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  // Ensure that xCluster DDL Replication system tables are not colocated.
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  params.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(params));
  // Create a colocated table so that we can run xCluster setup.
  ASSERT_OK(RunOnBothClusters([&](Cluster* cluster) -> Status {
    RETURN_NOT_OK(CreateYsqlTable(
        /*idx=*/1, /*num_tablets=*/1, cluster, /*tablegroup_name=*/{}, /*colocated=*/true));
    return Status::OK();
  }));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());

  for (auto* cluster : {&producer_cluster_, &consumer_cluster_}) {
    for (const auto& table : {xcluster::kDDLQueueTableName, xcluster::kDDLReplicatedTableName}) {
      auto yb_table_name = ASSERT_RESULT(
          GetYsqlTable(cluster, namespace_name, xcluster::kDDLQueuePgSchemaName, table));

      google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
      ASSERT_OK(cluster->client_->GetTabletsFromTableId(yb_table_name.table_id(), 0, &tablets));

      ASSERT_EQ(tablets.size(), 1);
      ASSERT_FALSE(IsColocationParentTableId(tablets[0].table_id()));
    }
  }
}

TEST_F(XClusterDDLReplicationTest, Bootstrapping) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(params));
  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());
}

TEST_F(XClusterDDLReplicationTest, BootstrappingEmptyTable) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  auto param = XClusterDDLReplicationTestBase::kDefaultParams;
  param.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(param));
  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  auto namespace_id =
      ASSERT_RESULT(XClusterTestUtils::GetNamespaceId(*producer_client(), namespace_name));
  auto bootstrap_required =
      ASSERT_RESULT(IsXClusterBootstrapRequired(kReplicationGroupId, namespace_id));
  EXPECT_EQ(bootstrap_required, true);
}

// Test that 'CREATE EXTENSION yb_xcluster_ddl_replication' is processed properly when the database
// already has an end-of-statement event trigger.
TEST_F(XClusterDDLReplicationTest, CreateExtensionWithPreexistingEndOfStatementTrigger) {
  ASSERT_OK(SetUpClusters());

  // pgaudit creates its own ddl_command_end and sql_drop event triggers.
  ASSERT_OK(producer_conn_->Execute("CREATE EXTENSION pgaudit"));

  ASSERT_OK(producer_conn_->Execute(
      "SET yb_xcluster_ddl_replication.TEST_replication_role_override = 'source'"));
  ASSERT_OK(producer_conn_->Execute("CREATE EXTENSION yb_xcluster_ddl_replication"));
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchAllAsString(
          "SELECT yb_data FROM yb_xcluster_ddl_replication.ddl_queue")),
      "");

  // DDLs after the extension is created are still captured.
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE t (key int PRIMARY KEY)"));
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchAllAsString(
          "SELECT yb_data->>'query' FROM yb_xcluster_ddl_replication.ddl_queue")),
      "CREATE TABLE t (key int PRIMARY KEY)");
}

// TODO(Julien): As part of #24888, undisable this or make this a test that this correctly fails
// with an error.
TEST_F(XClusterDDLReplicationTest, YB_DISABLE_TEST(BootstrappingWithNoTables)) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  auto param = XClusterDDLReplicationTestBase::kDefaultParams;
  param.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(param));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());
}

// Sets up replication, from a backup and restore, of an index whose column was renamed on the
// source before setup, so its column name differs from the target's, and checks that rows
// replicate through the index, also after a column rename and an index rename on the source.
TEST_F(XClusterDDLReplicationTest, RenameIndexedColumn) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(params));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE t (key int PRIMARY KEY, a int)"));
  ASSERT_OK(producer_conn_->Execute("CREATE INDEX t_a_idx ON t (a)"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE t RENAME COLUMN a TO a2"));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());

  const auto kIndexColumnNameQuery =
      "SELECT attname FROM pg_attribute WHERE attrelid = 't_a_idx'::regclass AND attnum = 1";
  ASSERT_EQ(ASSERT_RESULT(producer_conn_->FetchRow<std::string>(kIndexColumnNameQuery)), "a");
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<std::string>(kIndexColumnNameQuery)), "a2");

  auto count_on_target_through_index = [this](
      const std::string& index, const std::string& column) -> Result<int64_t> {
    const auto query = Format(
        "/*+ IndexOnlyScan(t $0) */ SELECT count(*) FROM t WHERE $1 >= 0", index, column);
    const auto plan = VERIFY_RESULT(consumer_conn_->FetchAllAsString("EXPLAIN " + query));
    SCHECK_FORMAT(
        plan.find(index) != std::string::npos, IllegalState, "Expected a scan of $0, got: $1",
        index, plan);
    return consumer_conn_->FetchRow<int64_t>(query);
  };

  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 50) AS i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(count_on_target_through_index("t_a_idx", "a2")), 50);

  ASSERT_OK(producer_conn_->Execute("ALTER TABLE t RENAME COLUMN a2 TO a3"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(51, 60) AS i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(count_on_target_through_index("t_a_idx", "a3")), 60);

  // Renaming an index bumps its schema version, so the target has to map a new source index
  // schema whose column names still differ from its own.
  ASSERT_OK(producer_conn_->Execute("ALTER INDEX t_a_idx RENAME TO t_a_idx2"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(61, 70) AS i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(count_on_target_through_index("t_a_idx2", "a3")), 70);
}

TEST_F(XClusterDDLReplicationTest, CreateTable) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Create a simple table.
  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name);

  // Create a table in a new schema.
  const std::string kNewSchemaName = "new_schema";
  ASSERT_OK(RunOnBothClusters([&](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    // TODO(jhe) can remove this once create schema is replicated.
    RETURN_NOT_OK(conn.Execute("SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1"));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE SCHEMA $0", kNewSchemaName));
    return Status::OK();
  }));
  {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0.$1($2 int)", kNewSchemaName, producer_table_name.table_name(),
        kKeyColumnName));
  }
  auto producer_table_name_new_schema = ASSERT_RESULT(GetYsqlTable(
      &producer_cluster_, producer_table_name.namespace_name(), kNewSchemaName,
      producer_table_name.table_name()));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name_new_schema);

  // Create a table under a new user.
  const std::string kNewUserName = "new_user";
  const std::string producer_table_name_new_user_str = producer_table_name.table_name() + "newuser";
  ASSERT_OK(RunOnBothClusters([&](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE USER $0 WITH PASSWORD '123'", kNewUserName));
    RETURN_NOT_OK(conn.Execute("SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1"));
    RETURN_NOT_OK(conn.ExecuteFormat("GRANT CREATE ON SCHEMA public TO $0", kNewUserName));
    return Status::OK();
  }));
  {
    ASSERT_OK(producer_conn_->ExecuteFormat("SET ROLE $0", kNewUserName));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0($1 int)", producer_table_name_new_user_str, kKeyColumnName));
    ASSERT_OK(producer_conn_->Execute("RESET ROLE"));

    // Also try connecting directly as the user.
    auto new_user_conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(namespace_name, kNewUserName));
    ASSERT_OK(new_user_conn.ExecuteFormat(
        "CREATE TABLE $0($1 int)", producer_table_name_new_user_str + "2", kKeyColumnName));
    // Ensure that we are still connected as new_user (ie no elevated permissions).
    ASSERT_EQ(ASSERT_RESULT(new_user_conn.FetchRowAsString("SELECT current_user")), kNewUserName);
  }
  auto producer_table_name_new_user = ASSERT_RESULT(GetYsqlTable(
      &producer_cluster_, producer_table_name.namespace_name(), producer_table_name.pgschema_name(),
      producer_table_name_new_user_str));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name_new_user);
}

TEST_F(XClusterDDLReplicationTest, TableInNonDefaultSchema) {
  ASSERT_OK(SetUpClustersAndReplication());
  // Create a table in a different schema and run DDLs on it while connected to the default schema.
  const std::string kSchemaName = "other_schema";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE SCHEMA $0", kSchemaName));

  const std::string kTableName = "test_tbl";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0.$1 (key int PRIMARY KEY)", kSchemaName, kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0.$1 VALUES (1)", kSchemaName, kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}, /*database_name=*/"", kSchemaName));

  // Perform a table rewrite on the table to test recreating the table with the same name.
  ASSERT_OK(producer_conn_->ExecuteFormat("TRUNCATE TABLE $0.$1", kSchemaName, kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0.$1 VALUES (2)", kSchemaName, kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}, /*database_name=*/"", kSchemaName));

  // Also validate that connecting to this schema is also handled.
  ASSERT_OK(producer_conn_->ExecuteFormat("SET search_path TO $0", kSchemaName));
  ASSERT_OK(producer_conn_->ExecuteFormat("TRUNCATE TABLE $0", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (3)", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}, /*database_name=*/"", kSchemaName));
}

TEST_F(XClusterDDLReplicationTest, DDLResolvesObjectsThroughFullSearchPath) {
  ASSERT_OK(SetUpClustersAndReplication());

  // A type that lives in public, standing in for an extension type like pgvector's `vector`.
  ASSERT_OK(producer_conn_->Execute("CREATE DOMAIN public.pos_int AS int CHECK (VALUE > 0)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The application uses its own schema first in the search path, with public after it.
  // The CREATE TABLE lands in app_schema but resolves pos_int through public.
  const std::string kSchemaName = "app_schema";
  const std::string kTableName = "app_items";
  ASSERT_OK(producer_conn_->ExecuteFormat("SET search_path TO $0, public", kSchemaName));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE SCHEMA $0", kSchemaName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key int PRIMARY KEY, v pos_int)", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10), (2, 20)", kTableName));

  // The target must replay the DDL with the same search path, so that pos_int resolves there too.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}, /*database_name=*/"", kSchemaName));
}

TEST_F(XClusterDDLReplicationTest, CreateTableWithNonZeroLogicalCommitTime) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Ensure that the ddl_queue poller handles commit times with non-zero logical components.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_increment_logical_commit_time) = true;
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO test_table_1 VALUES (1);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"test_table_1"}));
}

TEST_F(XClusterDDLReplicationTest, CreateTableInExistingConnection) {
  ASSERT_OK(SetUpClusters());
  {

    ASSERT_OK(
        CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    // Bootstrap here would have no effect because the database is empty so we skip it for the test.
    ASSERT_OK(CreateReplicationFromCheckpoint());

    // Here we create a table using a connection open before replication got set up.
    ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }

  {
    std::string row_count =
        ASSERT_RESULT(consumer_conn_->FetchRowAsString("SELECT count(*) FROM test_table_1;"));
    // Check that the CREATE TABLE DDL got replicated.
    ASSERT_EQ(row_count, "0");
  }
}

TEST_F(XClusterDDLReplicationTest, CreateTableWithEnum) {
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  // Bootstrap here would have no effect because the database is empty so we skip it for the test.
  ASSERT_OK(CreateReplicationFromCheckpoint());

  std::string expected;
  {
    ASSERT_OK(producer_conn_->Execute("CREATE TYPE color AS ENUM ('red', 'blue', 'green');"));
    ASSERT_OK(producer_conn_->Execute("CREATE TABLE t (paint_color color, amount INT);"));
    ASSERT_OK(
        producer_conn_->Execute("INSERT INTO t (paint_color, amount) VALUES "
                                "('red', 10), "
                                "('blue', 20), "
                                "('green', 30), "
                                "('red', 15), "
                                "('blue', 25);"));
    // PGConn can't handle enum values so have Postgres convert them to TEXT names.
    expected = ASSERT_RESULT(
        producer_conn_->FetchAllAsString("SELECT paint_color::TEXT, amount FROM t;"));
    LOG(INFO) << "expected table contents are: " << expected;
  }

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow({namespace_name}));
  {
    auto actual = ASSERT_RESULT(
        consumer_conn_->FetchAllAsString("SELECT paint_color::TEXT, amount FROM t;"));
    ASSERT_EQ(expected, actual);
  }
}

TEST_F(XClusterDDLReplicationTest, CreateTableWithPartitions) {
  ASSERT_OK(SetUpClustersAndReplication());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;

  ASSERT_OK(producer_conn_->Execute(R"(
    CREATE TABLE table_name (
        emp_id INT,
        hire_date DATE,
        region TEXT,
        dept_id INT,
        PRIMARY KEY (emp_id, hire_date, region),
        UNIQUE (dept_id, emp_id, hire_date, region)
    ) PARTITION BY HASH (emp_id);
    CREATE TABLE table_name_p0 PARTITION OF table_name
        FOR VALUES WITH (modulus 2, remainder 0);
    CREATE TABLE table_name_p1 PARTITION OF table_name
        FOR VALUES WITH (modulus 2, remainder 1);

    DROP TABLE table_name CASCADE;
  )"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;

  // Allow extra time for the DDLs to replicate now.
  propagation_timeout_ += MonoDelta::FromSeconds(60 * kTimeMultiplier);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow({namespace_name}));
}

TEST_F(XClusterDDLReplicationTest, CreateIndexWithPartitions) {
  ASSERT_OK(SetUpClustersAndReplication());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;

  ASSERT_OK(producer_conn_->Execute(R"(
    CREATE TABLE table_name (
        emp_id INT,
        hire_date DATE,
        region TEXT,
        dept_id INT,
        PRIMARY KEY (emp_id, hire_date, region)
    ) PARTITION BY HASH (emp_id);
    CREATE TABLE table_name_p0 PARTITION OF table_name
        FOR VALUES WITH (modulus 2, remainder 0);
    CREATE TABLE table_name_p1 PARTITION OF table_name
        FOR VALUES WITH (modulus 2, remainder 1);

    CREATE INDEX table_name_emp_hire_region_idx
        ON table_name (emp_id, hire_date, region);

    DROP INDEX table_name_emp_hire_region_idx;
    DROP TABLE table_name CASCADE;
  )"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;

  // Allow extra time for the DDLs to replicate now.
  propagation_timeout_ += MonoDelta::FromSeconds(60 * kTimeMultiplier);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow({namespace_name}));
}

// Tests that the target gets every index entry when a new index splits before the target replays
// its CREATE INDEX.
TEST_F(XClusterDDLReplicationTest, SplitIndexBeforeTargetCreatesIt) {
  ASSERT_OK(SetUpClustersAndReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tablet_split_of_xcluster_replicated_tables) = true;

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 500) i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute("CREATE INDEX t_v_idx ON t (v ASC)"));
  const auto index_name = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "t_v_idx"));
  std::shared_ptr<client::YBTable> index_table;
  ASSERT_OK(producer_client()->OpenTable(index_name, &index_table));
  // These index entries are only in the split parent's WAL, so they only reach the target if it
  // starts from the parent.
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(501, 1000) i"));
  ASSERT_OK(SplitTabletsOnce(producer_cluster_, index_table->id()));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO t SELECT i, i FROM generate_series(1001, 1500) i"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  propagation_timeout_ += MonoDelta::FromSeconds(60 * kTimeMultiplier);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(consumer_conn_->Execute("SET enable_seqscan = off"));
  const auto query = "SELECT count(*) FROM t WHERE v > 0";
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(query)));
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(query)), 1500);
}

TEST_F(XClusterDDLReplicationTest, MultistatementQuery) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Have to do this through ysqlsh -c since that sends the whole
  // query string as a single command.
  auto call_multistatement_query = [&](const std::string& query) -> Status {
    std::vector<std::string> args;
    args.push_back(GetPgToolPath("ysqlsh"));
    args.push_back("--host");
    args.push_back(producer_cluster_.pg_host_port_.host());
    args.push_back("--port");
    args.push_back(AsString(producer_cluster_.pg_host_port_.port()));
    args.push_back("-d");
    args.push_back(namespace_name);
    args.push_back("-c");
    args.push_back(query);

    auto output = VERIFY_RESULT(CallAdminVec(args));
    LOG(INFO) << "Command output: " << output;
    return Status::OK();
  };

  ASSERT_OK(
      call_multistatement_query("CREATE TABLE tbl1(i int PRIMARY KEY);"
                                "INSERT INTO tbl1 VALUES (1);"));
  ASSERT_OK(
      call_multistatement_query("SELECT 1;"
                                "CREATE TABLE tbl2(i int PRIMARY KEY);"));
  ASSERT_OK(
      call_multistatement_query("CREATE TEMP TABLE tmp1(i int PRIMARY KEY);"
                                "DROP TABLE tmp1;"
                                "INSERT INTO tbl2 VALUES(3);"
                                "CREATE TABLE tbl3(i int PRIMARY KEY);"));
  ASSERT_OK(
      call_multistatement_query("CREATE TABLE tbl4(key int);"
                                "CREATE UNIQUE INDEX ON tbl4(key);"));

  ASSERT_OK(
      call_multistatement_query("INSERT INTO tbl4 VALUES (1);"
                                "DROP TABLE tbl1, tbl2;"));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl4"}));
}

TEST_F(XClusterDDLReplicationTest, CreateIndex) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kBaseTableName = "base_table";
  const std::string kColumn2Name = "a";
  const std::string kColumn3Name = "b";

  // Create a base table.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY, $2 int, $3 text)", kBaseTableName, kKeyColumnName,
      kColumn2Name, kColumn3Name));
  const auto producer_base_table_name = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kBaseTableName));

  // Insert some rows.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2, i::text FROM generate_series(1, 100) as i;", kBaseTableName));
  {
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(VerifyWrittenRecords({kBaseTableName}));
  }

  // Create index on column 2.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX ON $0($1 ASC)", kBaseTableName, kColumn2Name));
  const auto kCol2CountStmt =
      Format("SELECT COUNT(*) FROM $0 WHERE $1 >= 0", kBaseTableName, kColumn2Name);
  ASSERT_TRUE(ASSERT_RESULT(producer_conn_->HasIndexScan(kCol2CountStmt)));

  // Verify index is replicated on consumer.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  {
    master::GetUniverseReplicationResponsePB resp;
    ASSERT_OK(VerifyUniverseReplication(&resp));
    EXPECT_EQ(resp.entry().tables_size(), 4);  // ddl_queue + base_table + index + sequences_data
  }
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(kCol2CountStmt)));

  // Create unique index on column 3.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX ON $0($1)", kBaseTableName, kColumn3Name));
  // Test inserting duplicate value.
  ASSERT_NOK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES(101, 101, '1');", kBaseTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES(0, 0, '0');", kBaseTableName));

  // Verify uniqueness constraint on consumer.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Bypass writes being blocked on target clusters.
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = true"));
  ASSERT_NOK(consumer_conn_->ExecuteFormat("INSERT INTO $0 VALUES(1, 1, '0');", kBaseTableName));
  ASSERT_NOK(consumer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES(101, 101, '1');", kBaseTableName));
  ASSERT_OK(consumer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES(101, 101, '101');", kBaseTableName));
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = false"));
}

TEST_F(XClusterDDLReplicationTest, IndexCreationImmediatelyAfterInsert) {
  // Test creating an index soon after inserting rows. Ensures that we are picking an appropriate
  // backfill time that isn't just the xCluster safe time (which may not work for ddl replication as
  // the ddl_queue table holds up safe time).
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  int64_t row_count = 20;
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE demo (k int primary key, v text, d timestamp default clock_timestamp())"));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO demo(k,v) SELECT x,x FROM generate_series(1, $0) x", row_count));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX ON demo(mod(yb_hash_code(k), 5) asc, d) SPLIT AT VALUES ((2), (4))"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto query =
      "SELECT k, mod(yb_hash_code(k), 5) FROM demo WHERE mod(yb_hash_code(k), 5) in (0,1,2,3,4)";
  auto producer_result = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
  auto consumer_result = ASSERT_RESULT(consumer_conn_->FetchAllAsString(query));

  LOG(INFO) << "producer output: " << producer_result;
  LOG(INFO) << "consumer output: " << consumer_result;
  ASSERT_EQ(producer_result, consumer_result);

  // Make sure we have cleared out the xcluster_table_info information by end of backfill.
  auto& catalog_manager = consumer_cluster_.mini_cluster_->mini_master()->catalog_manager_impl();
  {
    auto table_info = catalog_manager.GetTableInfoFromNamespaceNameAndTableName(
        YQLDatabase::YQL_DATABASE_PGSQL, namespace_name, "demo", "public");
    auto& table_info_pb = table_info->LockForRead()->pb;
    EXPECT_TRUE(!table_info_pb.has_xcluster_table_info())
        << AsString(table_info_pb.xcluster_table_info());
  }
  {
    auto table_info = catalog_manager.GetTableInfoFromNamespaceNameAndTableName(
        YQLDatabase::YQL_DATABASE_PGSQL, namespace_name, "demo_mod_d_idx", "public");
    auto& table_info_pb = table_info->LockForRead()->pb;
    EXPECT_TRUE(!table_info_pb.has_xcluster_table_info())
        << AsString(table_info_pb.xcluster_table_info());
  }
}

TEST_F(XClusterDDLReplicationTest, NonconcurrentBackfills) {
  // Test commands that trigger nonconcurrent backfills.
  // Want to ensure that we don't trigger the backfill on the target, otherwise we may see duplicate
  // rows.
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kBaseTableName = "base_table";
  const std::string kColumn2Name = "a";

  // Create a base table.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY, $2 int);", kBaseTableName, kKeyColumnName,
      kColumn2Name));

  // Insert some rows.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName));
  const auto producer_base_table_name = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kBaseTableName));
  {
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(VerifyWrittenRecords({kBaseTableName}));
  }

  // Create index nonconcurrently.
  const auto kNonconcurrentIndex = "nonconcurrent_index";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX NONCONCURRENTLY $0 ON $1($2 ASC)", kNonconcurrentIndex, kBaseTableName,
      kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Verify index is replicated on consumer and has proper count of rows.
  const auto kCol2CountStmt = Format(
      "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 >= 0", kNonconcurrentIndex,
      kBaseTableName, kColumn2Name);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(kCol2CountStmt)), 100);

  // Ensure that we can also create a unique index nonconcurrently.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX NONCONCURRENTLY ON $0($1)", kBaseTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Test adding a unique constraint, this will also trigger a nonconcurrent backfill.
  const auto kUniqueConstraintName = "unique_constraint";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ADD CONSTRAINT $1 UNIQUE($2);", kBaseTableName, kUniqueConstraintName,
      kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Verify unique constraint is replicated on consumer.
  const auto kUniqueCountStmt = Format(
      "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 >= 0", kUniqueConstraintName,
      kBaseTableName, kKeyColumnName);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(kUniqueCountStmt)), 100);
}

TEST_F(XClusterDDLReplicationTest, NonconcurrentBackfillsWithPartitions) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kPartitionedTableName = "partitioned_table";
  const auto kPartitionedIndexName = "partitioned_index";
  const std::string kColumn2Name = "a";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int PRIMARY KEY, $2 int) PARTITION BY RANGE ($1);",
      kPartitionedTableName, kKeyColumnName, kColumn2Name));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0_p1 PARTITION OF $0 FOR VALUES FROM (0) TO (100);", kPartitionedTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0_p2 PARTITION OF $0 FOR VALUES FROM (100) TO (200);", kPartitionedTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Insert some rows.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(51, 150) as i;", kPartitionedTableName));
  // Create partitioned index on the parent, this will cause nonconcurrent index creates on the
  // partitions. Make the table ranged so we can force an index scan later.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2 ASC);", kPartitionedIndexName, kPartitionedTableName,
      kColumn2Name));
  // Verify indexes on target.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  const auto kPartitionedIndexCountStmt = Format(
      "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 >= 0", kPartitionedIndexName,
      kPartitionedTableName, kColumn2Name);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(kPartitionedIndexCountStmt)), 100);

  // Also verify that we can create a unique index on the partitioned table.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX ON $0($1, $2);", kPartitionedTableName, kKeyColumnName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
}

TEST_F(XClusterDDLReplicationTest, DropInvalidIndexDoesNotHaltReplication) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kBaseTableName = "test_invalid_idx";
  const std::string kIndexName = "idx_invalid";
  const std::string kColumn2Name = "value";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY, $2 int);", kBaseTableName, kKeyColumnName,
      kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Insert rows with duplicate values to cause unique index creation to fail.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (1, 10), (2, 10), (3, 20);", kBaseTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kBaseTableName}));

  // Create unique index fails due to duplicate key violation.
  auto create_result = producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1($2)", kIndexName, kBaseTableName, kColumn2Name);
  ASSERT_NOK(create_result);
  ASSERT_STR_CONTAINS(create_result.ToString(), "duplicate key");

  // Verify index is invalid on producer.
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kIndexName)))
      << "Index should be INVALID";

  // Verify invalid index was not replicated to consumer using consumer_conn_ directly.
  auto consumer_index_exists = ASSERT_RESULT(consumer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kIndexName)));
  ASSERT_FALSE(consumer_index_exists) << "INVALID index should not exist on consumer";

  // Drop the invalid index.
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

  // Verify replication continues by writing more rows to the original table.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (4, 30), (5, 40);", kBaseTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kBaseTableName}));
}

// Test that an unnamed CREATE INDEX whose default name collides with an invalid index fails on
// the source.
TEST_F(XClusterDDLReplicationTest, DefaultIndexNameHeldByInvalidIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_xcluster_invalid_index_ddl_check) = true;
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kTableName = "test_default_name";
  const std::string kColumn2Name = "value";
  const std::string kDefaultIndexName = kTableName + "_" + kColumn2Name + "_idx";
  const std::string kExplicitIndexName = "explicit_idx";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY, $2 int);", kTableName, kKeyColumnName, kColumn2Name));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10), (2, 10);", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The duplicate values fail the backfill, leaving an invalid index holding the default name.
  auto create_result =
      producer_conn_->ExecuteFormat("CREATE UNIQUE INDEX ON $0($1)", kTableName, kColumn2Name);
  ASSERT_NOK(create_result);
  ASSERT_STR_CONTAINS(create_result.ToString(), "duplicate key");
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kDefaultIndexName)));

  // The source would pick <name>1 while the target would pick <name>.
  auto result = producer_conn_->ExecuteFormat("CREATE INDEX ON $0($1)", kTableName, kColumn2Name);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "already used by an invalid index");

  // An explicit name does not go through name selection.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2)", kExplicitIndexName, kTableName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kExplicitIndexName)));

  // Dropping the invalid index frees the default name.
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0", kDefaultIndexName));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX ON $0($1)", kTableName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kDefaultIndexName)));

  // A default name held by a valid index is skipped as usual, and both sides agree on the suffix.
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX ON $0($1)", kTableName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kDefaultIndexName + "1")));
}

// Test that CREATE INDEX on a partitioned table fails on the source when it would adopt an
// invalid partition index.
TEST_F(XClusterDDLReplicationTest, ParentIndexCannotAdoptInvalidPartitionIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_xcluster_invalid_index_ddl_check) = true;
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kParentTableName = "p";
  const std::string kPartitionTableName = "p0";
  const std::string kPartitionIndexName = "p0_v";
  const std::string kParentIndexName = "p_v";
  const std::string kDefaultPartitionIndexName = "p0_v_idx";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int, v int, PRIMARY KEY ($1, v)) PARTITION BY LIST (v);",
      kParentTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES IN (7);", kPartitionTableName,
      kParentTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (0, 7), (1, 7);", kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The duplicate values fail the backfill, leaving an invalid index on the source only.
  auto create_result = producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (v)", kPartitionIndexName, kPartitionTableName);
  ASSERT_NOK(create_result);
  ASSERT_STR_CONTAINS(create_result.ToString(), "duplicate key");
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kPartitionIndexName)));
  ASSERT_FALSE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kPartitionIndexName))));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "DELETE FROM $0 WHERE $1 = 1;", kParentTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The parent index would adopt the invalid partition index, so the source rejects it.
  auto result = producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (v)", kParentIndexName, kParentTableName);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "cannot attach invalid index");
  ASSERT_FALSE(ASSERT_RESULT(producer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kParentIndexName))));

  // Replication keeps flowing.
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (2, 7);", kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kParentTableName}));

  // Dropping the invalid index lets both sides build the same child index.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "DELETE FROM $0 WHERE $1 = 2;", kParentTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0", kPartitionIndexName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (v)", kParentIndexName, kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kParentIndexName)));
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kDefaultPartitionIndexName)));
}

// Test that ALTER INDEX ... ATTACH PARTITION fails on the source when the partition index is
// invalid.
TEST_F(XClusterDDLReplicationTest, CannotAttachInvalidPartitionIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_xcluster_invalid_index_ddl_check) = true;
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kParentTableName = "p";
  const std::string kPartitionTableName = "p0";
  const std::string kPartitionIndexName = "p0_v";
  const std::string kParentIndexName = "p_v";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int, v int, PRIMARY KEY ($1, v)) PARTITION BY LIST (v);",
      kParentTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES IN (7);", kPartitionTableName,
      kParentTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (0, 7), (1, 7);", kParentTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON ONLY $1 (v)", kParentIndexName, kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The duplicate values fail the backfill, leaving an invalid index on the source only.
  auto create_result = producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (v)", kPartitionIndexName, kPartitionTableName);
  ASSERT_NOK(create_result);
  ASSERT_STR_CONTAINS(create_result.ToString(), "duplicate key");
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kPartitionIndexName)));
  ASSERT_FALSE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kPartitionIndexName))));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "DELETE FROM $0 WHERE $1 = 1;", kParentTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The target has no such index to attach, so the source rejects it.
  // Without the fix, the test will fail.
  auto result = producer_conn_->ExecuteFormat(
      "ALTER INDEX $0 ATTACH PARTITION $1", kParentIndexName, kPartitionIndexName);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "cannot attach invalid index");
  ASSERT_FALSE(ASSERT_RESULT(producer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_inherits WHERE inhrelid = '$0'::regclass)",
      kPartitionIndexName))));

  // Replication keeps flowing.
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (2, 7);", kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kParentTableName}));

  // Rebuilding the partition index lets both sides attach it and validate the parent.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "DELETE FROM $0 WHERE $1 = 2;", kParentTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0", kPartitionIndexName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (v)", kPartitionIndexName, kPartitionTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER INDEX $0 ATTACH PARTITION $1", kParentIndexName, kPartitionIndexName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kPartitionIndexName)));
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kParentIndexName)));
}

// Test that CREATE INDEX on a partitioned table can adopt an invalid ON ONLY index.
TEST_F(XClusterDDLReplicationTest, ParentIndexAdoptsInvalidOnOnlyIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_xcluster_invalid_index_ddl_check) = true;
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kTopTableName = "top";
  const std::string kSubTableName = "sub";
  const std::string kSubIndexName = "sub_v";
  const std::string kTopIndexName = "top_v";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (k int, v int, PRIMARY KEY (k, v)) PARTITION BY LIST (v);",
      kTopTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES IN (7) PARTITION BY LIST (k);",
      kSubTableName, kTopTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0_0 PARTITION OF $0 FOR VALUES IN (0);", kSubTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON ONLY $1 (v)", kSubIndexName, kSubTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kSubIndexName)));
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kSubIndexName)));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1 (v)", kTopIndexName, kTopTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  const auto kAttachedStmt = Format(
      "SELECT EXISTS(SELECT 1 FROM pg_inherits WHERE inhrelid = '$0'::regclass "
      "AND inhparent = '$1'::regclass)",
      kSubIndexName, kTopIndexName);
  ASSERT_TRUE(ASSERT_RESULT(producer_conn_->FetchRow<bool>(kAttachedStmt)));
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(kAttachedStmt)));
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kTopIndexName)));
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kTopIndexName)));
}

TEST_F(XClusterDDLReplicationTest, DropPartitionedIndexOnOnlyReplicates) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kParentTableName = "test_partitioned";
  const std::string kPartitionName = "test_partitioned_p1";
  const std::string kIndexName = "idx_partitioned_only";
  const std::string kColumn2Name = "value";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY, $2 int) PARTITION BY RANGE ($1);",
      kParentTableName, kKeyColumnName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES FROM (1) TO (100);",
      kPartitionName, kParentTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // ON ONLY creates an index marked invalid until attached to a partition index.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON ONLY $1($2)", kIndexName, kParentTableName, kColumn2Name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify index is invalid on producer.
  ASSERT_FALSE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kIndexName)))
      << "Index should be INVALID on producer";

  // Verify the invalid index was replicated to consumer.
  auto consumer_index_exists = ASSERT_RESULT(consumer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kIndexName)));
  ASSERT_TRUE(consumer_index_exists) << "Partitioned index should exist on consumer";

  // Create a child index and attach it to verify the ATTACH PARTITION path.
  const std::string kPartIdxName = "idx_partition_child";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2)", kPartIdxName, kPartitionName, kColumn2Name));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER INDEX $0 ATTACH PARTITION $1", kIndexName, kPartIdxName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify parent index is now valid on both clusters.
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*producer_conn_, kIndexName)));
  ASSERT_TRUE(ASSERT_RESULT(IsIndexValid(*consumer_conn_, kIndexName)))
      << "Attached index did not become valid on consumer";

  // Cleanup: drop the parent index.
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify the drop was replicated.
  consumer_index_exists = ASSERT_RESULT(consumer_conn_->FetchRow<bool>(Format(
      "SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kIndexName)));
  ASSERT_FALSE(consumer_index_exists) << "Dropped index should not exist on consumer";

  // Verify replication continues.
  const std::string kSecondTableName = "verify_replication_works2";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0($1 int PRIMARY KEY);", kSecondTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (1), (2), (3);", kSecondTableName));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kSecondTableName}));
}

TEST_F(XClusterDDLReplicationTest, AttachPartitionWhenParentHasIndex) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kParentTable = "main_table";
  const std::string kExistingPart = "main_table_p1";
  const std::string kNewPart = "part_table";
  const std::string kParentIndex = "main_table_v_idx";
  const std::string kKeyCol = "key";
  const std::string kPartCol = "p";
  const std::string kValCol = "v";

  // Parent with one partition and a partitioned index. ATTACH of another partition later will
  // create a matching child index on the new partition as a side effect.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int, $2 text, $3 int, PRIMARY KEY ($1, $2)) PARTITION BY LIST ($2)",
      kParentTable, kKeyCol, kPartCol, kValCol));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES IN ('p1')", kExistingPart, kParentTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1 ($2)", kParentIndex, kParentTable, kValCol));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Standalone table (no index), then ATTACH - this will create a child index as well.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int, $2 text, $3 int, PRIMARY KEY ($1, $2))", kNewPart, kKeyCol,
      kPartCol, kValCol));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ATTACH PARTITION $1 FOR VALUES IN ('p2')", kParentTable, kNewPart));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // CREATE TABLE PARTITION OF also creates a matching child index since the parent already has
  // a partitioned index.
  const std::string kCreatedPart = "main_table_p3";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES IN ('p3')", kCreatedPart, kParentTable));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (1, 'p1', 10), (2, 'p2', 20), (3, 'p3', 30)", kParentTable));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kParentTable}));

  const auto kIndexScan = Format(
      "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 >= 0", kParentIndex, kParentTable,
      kValCol);
  ASSERT_EQ(ASSERT_RESULT(producer_conn_->FetchRow<int64_t>(kIndexScan)), 3);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(kIndexScan)), 3);
}

TEST_F(XClusterDDLReplicationTest, AlterPhantomIndexLifecycleDoesNotHaltReplication) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kTableName = "schema_test_table";
  const std::string kIdxName = "idx_phantom_schema";
  const std::string kIdxNewName = "idx_phantom_renamed";
  const std::string kSchemaName = "new_index_schema";

  // Setup table with duplicate data and a new schema.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0(key int PRIMARY KEY, val int);", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10), (2, 10);", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE SCHEMA $0;", kSchemaName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Create unique index fails on producer and is not created on consumer.
  ASSERT_NOK_STR_CONTAINS(
      producer_conn_->ExecuteFormat(
          "CREATE UNIQUE INDEX $0 ON $1((val + 0));", kIdxName, kTableName),
      "duplicate key");

  // ALTER INDEX attribute change on the phantom index.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER INDEX $0 ALTER COLUMN 1 SET STATISTICS 100;", kIdxName));

  // ALTER INDEX tablespace change on the phantom index.
  ASSERT_OK(producer_conn_->Execute("CREATE TABLESPACE dummy_ts LOCATION '/tmp/dummy_path';"));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER INDEX $0 SET TABLESPACE dummy_ts;", kIdxName));

  // Rename the phantom index.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER INDEX $0 RENAME TO $1;", kIdxName, kIdxNewName));

  // Move the parent table to a new schema (indexes follow implicitly).
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 SET SCHEMA $1;", kTableName, kSchemaName));

  // Drop the phantom index (renamed, now in the new schema).
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP INDEX $0.$1;", kSchemaName, kIdxNewName));

  // Verify replication continues by writing more rows to the original table.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0.$1 VALUES (3, 30), (4, 40);", kSchemaName, kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}, /*database_name=*/"", kSchemaName));
}

TEST_F(XClusterDDLReplicationTest, ExactlyOnceReplication) {
  // Test that DDLs are only replicated exactly once.
  const int kNumTablets = 3;

  ASSERT_OK(SetUpClustersAndReplication());

  // Fail next DDL query and continue to process it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = true;

  // Pause replication so we can accumulate a few DDLs.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  const int kNumTables = 3;
  std::vector<client::YBTableName> producer_table_names;
  for (int i = 0; i < kNumTables; ++i) {
    producer_table_names.push_back(ASSERT_RESULT(CreateYsqlTable(
        /*idx=*/i, kNumTablets, &producer_cluster_)));
    // Wait for apply safe time to increase.
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_xcluster_consistent_wal_safe_time_frequency_ms));
  }

  StringWaiterLogSink fail_at_end_log("Failing due to xcluster_ddl_queue_handler_fail_at_end");

  // Resume replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));

  // Wait for the first failure. It can take longer than the check below, and if the flag is
  // cleared before it, the batch succeeds on the first try and the retry is never tested.
  ASSERT_OK(fail_at_end_log.WaitFor(kTimeout));

  // Safe time should not advance.
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());

  // Allow processing to continue.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  for (int i = 0; i < kNumTables; ++i) {
    InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_names[i]);
  }
}

TEST_F(XClusterDDLReplicationTest, DDLsWithinTransaction) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Run a bunch of DDLs within a transaction, each of which depend on previous ones so the exact
  // ordering matters. If the target tries to run in any other order it will get stuck.
  ASSERT_OK(producer_conn_->Execute("BEGIN"));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table_1 RENAME TO test_table_2;"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table_2 ADD COLUMN a int;"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table_2 RENAME COLUMN a TO b;"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table_2 DROP COLUMN b;"));
  ASSERT_OK(producer_conn_->Execute("COMMIT"));

  ASSERT_OK(PrintDDLQueue(producer_cluster_));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", "test_table_2"))));

  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table->name());
}

TEST_F(XClusterDDLReplicationTest, RenameConstraint) {
  // Test renaming various types of constraints.
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE parent_table (id int PRIMARY KEY)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE child_table (id int PRIMARY KEY, parent_id int REFERENCES parent_table(id), "
      "val int CONSTRAINT val_check CHECK (val > 0), uval int CONSTRAINT uval_uniq UNIQUE)"));

  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE child_table RENAME CONSTRAINT child_table_parent_id_fkey TO fkey_renamed"));
  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE child_table RENAME CONSTRAINT val_check TO val_check_renamed"));
  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE child_table RENAME CONSTRAINT uval_uniq TO uval_uniq_renamed"));
  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE child_table RENAME CONSTRAINT child_table_pkey TO pkey_renamed"));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kConstraintNamesQuery =
      "SELECT conname FROM pg_constraint WHERE conrelid = 'child_table'::regclass "
      "ORDER BY conname";
  auto producer_constraints =
      ASSERT_RESULT(producer_conn_->FetchAllAsString(kConstraintNamesQuery));
  auto consumer_constraints =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString(kConstraintNamesQuery));
  ASSERT_EQ(producer_constraints, consumer_constraints);
  ASSERT_STR_CONTAINS(consumer_constraints, "fkey_renamed");
  ASSERT_STR_CONTAINS(consumer_constraints, "val_check_renamed");
  ASSERT_STR_CONTAINS(consumer_constraints, "uval_uniq_renamed");
  ASSERT_STR_CONTAINS(consumer_constraints, "pkey_renamed");
}

TEST_F(XClusterDDLReplicationTest, FailAsyncInsertPackedSchema) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE test_table_1 (key int PRIMARY KEY) SPLIT INTO 2 TABLETS;"));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Get the target tablet ids.
  auto target_table = ASSERT_RESULT(
      GetYsqlTable(&consumer_cluster_, namespace_name, /*schema_name*/ "", "test_table_1"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> target_tablet_locations;
  ASSERT_OK(consumer_cluster_.client_->GetTabletsFromTableId(
      target_table.table_id(), 0, &target_tablet_locations));
  ASSERT_EQ(target_tablet_locations.size(), 2);
  std::vector<TabletId> target_tablet_ids{
      target_tablet_locations[0].tablet_id(), target_tablet_locations[1].tablet_id()};

  // Fail InsertPackedSchemaForXClusterTarget requests for the first tablet. This will cause the
  // first tablet to miss schema versions that the second tablet has.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_async_insert_packed_schema_for_tablet_id) =
      target_tablet_ids[0];

  // Run many ALTER TABLEs to cause many InsertPackedSchemaForXClusterTarget requests.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table_1 ADD COLUMN a int;"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO test_table_1 SELECT i, i FROM generate_series(0, 10) as i"));

  // Small delay.
  SleepFor(3s);

  // Allow the first tablet to make progress now.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_async_insert_packed_schema_for_tablet_id) = "";

  // Perform some leader stepdowns on the target. This will cause new heartbeats to be sent to the
  // master, which will notice the incorrect schema versions and force an update.
  for (const auto& tablet_id : target_tablet_ids) {
    ASSERT_OK(
        WaitUntilTabletHasLeader(consumer_cluster(), tablet_id, CoarseMonoClock::Now() + kTimeout));
    const auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(consumer_cluster(), tablet_id));
    ASSERT_OK(StepDown(leader_peer, /*new_leader_uuid=*/"", ForceStepDown::kTrue));
  }
  // After the stepdown, the first tablet should try to rerun InsertPackedSchemaForXClusterTarget.

  // We should still be able to eventually make progress.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  LOG(INFO) << "SELECT result: "
            << ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM test_table_1"));
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"test_table_1"}));
}

TEST_F(XClusterDDLReplicationTest, PauseTargetOnRepeatedFailures) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Cause the target to fail the DDLs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;

  const auto alter_query = "ALTER TABLE test_table_1 RENAME TO test_table_2;";
  ASSERT_OK(producer_conn_->Execute(alter_query));

  // Replication should not continue. Wait till we see replication errors.
  ASSERT_OK(
      StringWaiterLogSink("DDL replication is paused due to repeated failures").WaitFor(kTimeout));

  // Stop failing DDLs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;

  // Replication should not resume until we recreate the ddl_queue poller.
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());

  // Resume replication by pausing and unpausing, this will recreate the pollers.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));
  SleepFor(MonoDelta::FromSeconds(1));
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));

  // Replication should resume and rows should replicate.
  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", "test_table_2"))));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table->name());
}

TEST_F(XClusterDDLReplicationTest, DuplicateTableNames) {
  // Test that when there are multiple tables with the same name, we are able to correctly link the
  // target tables to the correct source tables.

  const int kNumTablets = 3;
  const int kNumRowsTable1 = 10;
  const int kNumRowsTable2 = 3 * kNumRowsTable1;
  ASSERT_OK(SetUpClustersAndReplication());

  // Pause replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  // Create a table on the producer.
  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, kNumTablets, &producer_cluster_));
  // Insert some rows into the first table.
  auto producer_table = ASSERT_RESULT(GetProducerTable(producer_table_name));
  ASSERT_OK(InsertRowsInProducer(0, kNumRowsTable1, producer_table));

  // Drop the table, it should move to HIDDEN state.
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP TABLE $0", producer_table_name.table_name()));

  // Create a new table with the same name.
  auto producer_table_name2 = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, kNumTablets, &producer_cluster_));
  // Insert a different number of rows into the second table.
  auto producer_table2 = ASSERT_RESULT(GetProducerTable(producer_table_name2));
  ASSERT_OK(InsertRowsInProducer(100, 100 + kNumRowsTable2, producer_table2));

  // Resume replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify that we only see the second table, and that it has the right number of rows.
  ASSERT_OK(WaitForRowCount(producer_table_name2, kNumRowsTable2, &consumer_cluster_));

  // Ensure that we can write more rows to this table still.
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name2);
}

TEST_F(XClusterDDLReplicationTest, RepeatedCreateAndDropTable) {
  // Test when a table is created and dropped multiple times.
  // Decrease number of iterations for slower build types.
  const int kNumIterations = (IsSanitizer() || kIsMac) ? 3 : 10;
  ASSERT_OK(SetUpClustersAndReplication());

  // Pause replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  for (int i = 0; i < kNumIterations; i++) {
    ASSERT_OK(producer_conn_->Execute("DROP TABLE IF EXISTS live_die_repeat"));
    ASSERT_OK(producer_conn_->Execute("CREATE TABLE live_die_repeat(a int)"));
    ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO live_die_repeat VALUES($0)", i + 1));
  }

  // Resume replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Ensure table has the correct row at the end.
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT COUNT(*) FROM live_die_repeat")), 1);
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int32>("SELECT * FROM live_die_repeat")),
      kNumIterations);
}

TEST_F(XClusterDDLReplicationTest, AddRenamedTable) {
  // Test that when a table is renamed, the new table is correctly linked to the source table.
  const std::string kTableNewName = "renamed_table";

  ASSERT_OK(SetUpClustersAndReplication());

  // Pause replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  // Create a table on the producer.
  auto producer_table_name_original = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));
  // Insert some rows into the table.
  auto producer_table = ASSERT_RESULT(GetProducerTable(producer_table_name_original));
  ASSERT_OK(InsertRowsInProducer(0, 10, producer_table));

  // Rename the table.
  // TODO(#23951) remove manual flag once we support ALTERs.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1"));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 RENAME TO $1", producer_table_name_original.table_name(), kTableNewName));

  // Insert some more rows into the table.
  auto producer_table_name_renamed = producer_table_name_original;
  producer_table_name_renamed.set_table_name(kTableNewName);
  producer_table = ASSERT_RESULT(GetProducerTable(producer_table_name_renamed));
  ASSERT_OK(InsertRowsInProducer(10, 30, producer_table));

  // Resume replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));

  // TODO(#23951) need to wait for create and manually run the DDL on the target side for now.
  ASSERT_OK(StringWaiterLogSink("Successfully processed entry").WaitFor(kTimeout));
  ASSERT_OK(consumer_conn_->ExecuteFormat(
      "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1"));
  ASSERT_OK(consumer_conn_->ExecuteFormat(
      "ALTER TABLE $0 RENAME TO $1", producer_table_name_original.table_name(), kTableNewName));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  ASSERT_OK(VerifyWrittenRecords({kTableNewName}));
}

TEST_F(XClusterDDLReplicationTest, CreateColocatedTables) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kNewTableName = "new_colocated_table";
  const auto kNumTables = 3;

  for (int i = 0; i < kNumTables; i++) {
    const auto table_name = kNewTableName + std::to_string(i);
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int)", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 rename column key to a", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i FROM generate_series(101, 200) as i", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 rename column a to key", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i FROM generate_series(201, 300) as i", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 add column a int", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i*2 FROM generate_series(301, 400) as i", table_name));
  }

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  for (int i = 0; i < kNumTables; i++) {
    const auto table_name = kNewTableName + std::to_string(i);
    ASSERT_OK(VerifyWrittenRecords({table_name}));
  }
}

TEST_F(XClusterDDLReplicationTest, CreateColocatedIndexes) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kNewTableName = "new_colocated_table";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key int PRIMARY KEY, a int, b text)", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2, i::text FROM generate_series(1, 100) as i;", kNewTableName));

  // Ensure the base table CREATE is fully replicated and applied on the target before pausing DDL
  // replication. Otherwise, if the target's DDL queue handler is still catching up on this CREATE
  // TABLE when we pause, it repeatedly fails that unrelated DDL and can hit the max-retries cap,
  // permanently pausing DDL replication (which would never recover once we unpause).
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Pause DDL replication to test that we handle the index data correctly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ysql_operation_lease_ttl_ms) = 10000;

  // Create index on column a and insert some more rows.
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX ON $0(a DESC)", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2, i::text FROM generate_series(101, 200) as i;", kNewTableName));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kNewTableName}));

  // Ensure that the index is correctly replicated.
  const auto kCol2CountStmt = Format("SELECT COUNT(*) FROM $0 WHERE a >= 0", kNewTableName);
  ASSERT_TRUE(ASSERT_RESULT(producer_conn_->HasIndexScan(kCol2CountStmt)));
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(kCol2CountStmt)));

  // Test unique index on column b.
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE UNIQUE INDEX ON $0(b)", kNewTableName));
  // Test inserting duplicate value.
  ASSERT_NOK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES(-1, -1, '1');", kNewTableName));

  // Verify uniqueness constraint on consumer.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Bypass writes being blocked on target clusters.
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = true"));
  ASSERT_NOK(consumer_conn_->ExecuteFormat("INSERT INTO $0 VALUES(-1, -1, '1');", kNewTableName));
  ASSERT_OK(consumer_conn_->ExecuteFormat("INSERT INTO $0 VALUES(-1, -1, '-1');", kNewTableName));
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = false"));
}

TEST_F(XClusterDDLReplicationTest, CreateColocatedTableWithPause) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Fail the DDL apply, but let replication to the colocated tablet keep running.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  const auto kNewTableName = "new_colocated_table";

  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 add column a int", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 add column b int", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i*2, i*3 FROM generate_series(101, 200) as i", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 drop column a", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 rename column b to a", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i*3 FROM generate_series(201, 300) as i", kNewTableName));

  // Ensure that the colocated table is able to be fully replicated.
  auto colocated_parent_table_id = ASSERT_RESULT(GetColocatedDatabaseParentTableId());
  ASSERT_OK(WaitForReplicationDrain(
      /*expected_num_nondrained=*/0, kRpcTimeout, /*target_time=*/std::nullopt,
      {colocated_parent_table_id}));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kNewTableName))));
  auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kNewTableName))));
  ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));

  // Verify that xcluster table info is cleaned up.
  auto target_table_info = ASSERT_RESULT(consumer_cluster_.mini_cluster_->GetLeaderMiniMaster())
                               ->catalog_manager_impl()
                               .GetTableInfo(consumer_table->id());
  LOG(INFO) << "Table info: " << target_table_info->LockForRead()->pb.ShortDebugString();
  EXPECT_FALSE(target_table_info->LockForRead()->pb.has_xcluster_table_info());
  // Replication info should no longer have any historical schemas for this colocation id.
  auto replication_info =
      ASSERT_RESULT(GetUniverseReplicationInfo(consumer_cluster_, kReplicationGroupId));
  LOG(INFO) << "Replication info: " << replication_info.ShortDebugString();
  auto target_namespace_info =
      replication_info.entry().db_scoped_info().target_namespace_infos().at(
          consumer_table->name().namespace_id());
  EXPECT_EQ(target_namespace_info.colocated_historical_schema_packings_size(), 0);
}

TEST_F(XClusterDDLReplicationTest, CreateColocatedTableWithSourceFailures) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kNewTableName = "new_colocated_table";
  const auto kColocationId = 123456;

  // Pause any processing of DDLs so we can accumulate some pending schemas.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;

  // First fail creating a colocated table on the source.
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1"));
  ASSERT_NOK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (a text) WITH (colocation_id=$1)", kNewTableName, kColocationId));

  // Now create the table successfully using the same colocation id but different schemas.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key int, b text) WITH (colocation_id=$1)", kNewTableName, kColocationId));
  // Perform some additional DDLs.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 DROP COLUMN b", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", kNewTableName));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kNewTableName))));
  auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kNewTableName))));
  ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));

  // Target schema version will be 5 in the end.
  // Pending schemas:
  // - 0 for the failed create table
  // - 1 for the successful create table
  // - 2 for the drop column (second part has the same schema, so doesn't get added)
  // After the DDLs run on the target:
  // - 3 for the create table
  // - 4 for the drop column
  // - 5 for the second part of the drop column
  EXPECT_EQ(consumer_table->schema().version(), 5);
}

TEST_F(XClusterDDLReplicationTest, CreateColocatedTableWithTargetFailures) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kNewTableName = "new_colocated_table";

  // Allow DDLs through but fail them at the end of execution.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  // Bump up the number of retries to ensure that we don't hit the limit.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kNewTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", kNewTableName));

  SleepFor(MonoDelta::FromSeconds(2));  // Sleep for a bit to allow DDLs to continue to fail.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kNewTableName}));

  // Test another alter + inserts.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;

  const auto kNewTableName2 = "renamed_colocated_table";
  ASSERT_OK(
      producer_conn_->ExecuteFormat("ALTER TABLE $0 RENAME TO $1", kNewTableName, kNewTableName2));
  // Also create an index as part of adding a unique index.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 add column b int unique", kNewTableName2));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i*2 FROM generate_series(101, 200) as i", kNewTableName2));

  SleepFor(MonoDelta::FromSeconds(2));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kNewTableName2}));
}

TEST_F(XClusterDDLReplicationTest, ColocatedHistoricalSchemasWithCompactions) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto kNewTableName = "new_colocated_table";
  const auto kNumTables = 3;

  // Pause any processing of DDLs so we can accumulate some pending schemas.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  std::vector<std::string> table_names;
  for (int i = 0; i < kNumTables; i++) {
    const auto table_name = kNewTableName + std::to_string(i);
    table_names.push_back(table_name);
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int)", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 add column a int", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 add column b int", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i*2, i*3 FROM generate_series(101, 200) as i", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 drop column a", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 rename column b to a", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i*3 FROM generate_series(201, 300) as i", table_name));
  }

  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Compact only the colocated tablet. Ensure that we don't lose any historical schemas.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 10;
  // Sleep past the retention interval. XCluster safe time should be holding up clean up.
  SleepFor(MonoDelta::FromSeconds(FLAGS_timestamp_history_retention_interval_sec + 5));

  // Get the colocated database parent table ID and compact only that tablet
  auto colocated_table_id = ASSERT_RESULT(GetColocatedDatabaseParentTableId(&consumer_cluster_));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(consumer_cluster_.client_->GetTabletsFromTableId(colocated_table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  const auto colocated_tablet_id = tablets[0].tablet_id();
  // TODO(#28124): Replace this with CompactTablets, currently replicated_ddls is compacted due to
  // a bug which results in "Snapshot too old" errors.
  // ASSERT_OK(consumer_cluster()->CompactTablets());
  ASSERT_OK(consumer_cluster()->CompactTablet(colocated_tablet_id));

  // Fail the first create table on the target.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  // Compact to ensure no rows are lost due to retrying the create table.
  ASSERT_OK(consumer_cluster()->CompactTablet(colocated_tablet_id));

  // Now resume DDLs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(VerifyWrittenRecords(table_names));
  // Run another compaction.
  ASSERT_OK(consumer_cluster()->CompactTablet(colocated_tablet_id));
  // Rows should still be equal.
  ASSERT_OK(VerifyWrittenRecords(table_names));
}

TEST_F(XClusterDDLReplicationTest, AlterExistingColocatedTable) {
  // Test alters on a table that is already part of replication.
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(
      producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN j int", kInitialColocatedTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 100) as i", kInitialColocatedTableName));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
      &producer_cluster_, namespace_name, /*schema_name*/ "", kInitialColocatedTableName))));
  auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(GetYsqlTable(
      &producer_cluster_, namespace_name, /*schema_name*/ "", kInitialColocatedTableName))));
  ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));
}

class XClusterTransactionalDDLReplicationTest : public XClusterDDLReplicationTest,
                                                public ::testing::WithParamInterface<bool> {
 public:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    XClusterDDLReplicationTest::SetUp();
  }
};

INSTANTIATE_TEST_CASE_P(
    Colocation, XClusterTransactionalDDLReplicationTest, ::testing::Values(false, true));

TEST_P(XClusterTransactionalDDLReplicationTest, AltersInTransaction) {
  const bool is_colocated = GetParam();
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = is_colocated;
  ASSERT_OK(SetUpClustersAndReplication(params));

  std::string table_name;
  if (is_colocated) {
    table_name = kInitialColocatedTableName;
  } else {
    table_name = "test_table";
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0 (key int PRIMARY KEY)", table_name));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "BEGIN; "
      "ALTER TABLE $0 ADD COLUMN a int; "
      "ALTER TABLE $0 ADD COLUMN b text; "
      "ALTER TABLE $0 DROP COLUMN b; "
      "ALTER TABLE $0 RENAME COLUMN a TO val; "
      "COMMIT",
      table_name));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i*2 FROM generate_series(1, 100) as i", table_name));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", table_name))));
  auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", table_name))));
  ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));
}

TEST_F(XClusterDDLReplicationTest, ExtraOidAllocationsOnTarget) {
  const auto kNumIterations = 20;
  ASSERT_OK(SetUpClustersAndReplication());
  google::SetVLOGLevel("catalog_manager*", 1);
  google::SetVLOGLevel("pg_client_service*", 1);

  {
    /*
     * Do extra OID allocations on the target that do not happen on the source.
     *
     * Most obviously, a manual DDL will do this but we are using that here as a stand-in for any
     * DDL weirdness that causes an extra OID allocation when a replicated DDL is run on the target
     * vs when it is run on the source.
     */
    ASSERT_OK(consumer_conn_->Execute(
        "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1"));
    for (int i = 0; i < kNumIterations; i++) {
      ASSERT_OK(consumer_conn_->ExecuteFormat(
          "CREATE TYPE my_manual_enum_$0 AS ENUM ('label')", i));
    }
  }

  {
    // See if the allocations a replicated DDL does collide with the extra allocations above.
    for (int i = 0; i < kNumIterations; i++) {
      ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TYPE my_enum_$0 AS ENUM ('label')", i));
    }
  }

  // Wait to see if applying the DDL on the target runs into problems.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
}

TEST_F(XClusterDDLReplicationTest, IncrementalSafeTimeBumpWithDdlQueueStepdowns) {
  // Test that we correctly finish processing a batch when the ddl_queue poller moves.
  // Need to ensure that we don't call GetChanges before the batch is complete, otherwise we may
  // miss processing some commit_times/DDLs.
  const auto kTableName = "test_table";
  const auto kTableNameRename = "renamed_table";
  ASSERT_OK(SetUpClustersAndReplication());

  auto get_and_verify_safe_time_batch =
      [&](int expected_size, bool expected_has_apply_safe_time) -> Result<xcluster::SafeTimeBatch> {
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
    auto safe_time_batch = VERIFY_RESULT(FetchSafeTimeBatchFromReplicatedDdls());
    SCHECK_EQ(safe_time_batch.commit_times.size(), expected_size, IllegalState, "Unexpected size");
    if (expected_has_apply_safe_time) {
      SCHECK(safe_time_batch.apply_safe_time, IllegalState, "Expected apply safe time");
    } else {
      SCHECK(!safe_time_batch.apply_safe_time, IllegalState, "Unexpected apply safe time");
    }
    return safe_time_batch;
  };

  // Keep track of the commit times ddl_queue bumps the safe time to.
  std::set<HybridTime> bumped_commit_times;
  SyncPoint::GetInstance()->SetCallBack(
      "XClusterDDLQueueHandler::DdlQueueSafeTimeBumped", [&bumped_commit_times](void* arg) {
        bumped_commit_times.insert(*static_cast<HybridTime*>(arg));
      });
  SyncPoint::GetInstance()->EnableProcessing();

  // Start with replication paused so we can accumulate some pending DDLs.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN a int", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 1000) as i", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX ON $0(a)", kTableName));

  // Resume replication but keep DDL replication paused.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));

  // Verify the persisted safe time batch in replicated_ddls. Expect to have a commit time for each
  // DDL above, and should have an apply_safe_time to signify a complete batch.
  auto safe_time_batch = ASSERT_RESULT(get_and_verify_safe_time_batch(
      /*expected_size=*/3, /*expected_has_apply_safe_time=*/true));

  // Run some more DDLs.
  ASSERT_OK(
      producer_conn_->ExecuteFormat("ALTER TABLE $0 RENAME TO $1", kTableName, kTableNameRename));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 DROP COLUMN a", kTableNameRename));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1001, 2000) as i", kTableNameRename));

  // Should not see a change in safe time batch yet.
  auto safe_time_batch_before_restart = ASSERT_RESULT(get_and_verify_safe_time_batch(
      /*expected_size=*/3, /*expected_has_apply_safe_time=*/true));
  ASSERT_EQ(safe_time_batch, safe_time_batch_before_restart);

  // Restart both sides. The ddl_queue poller should not fetch any new DDLs until it completes
  // processing of its current batch.
  ASSERT_OK(StepDownDdlQueueTablet(producer_cluster_));
  ASSERT_OK(StepDownDdlQueueTablet(consumer_cluster_));

  // Verify that current safe time batch has not changed (ie we are still processing the current
  // batch and have not called GetChanges to get a new batch).
  auto safe_time_batch_after_restart = ASSERT_RESULT(get_and_verify_safe_time_batch(
      /*expected_size=*/3, /*expected_has_apply_safe_time=*/true));
  ASSERT_EQ(safe_time_batch, safe_time_batch_after_restart);

  // Unpause replication.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify row counts.
  auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kTableNameRename))));
  auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(
      GetYsqlTable(&consumer_cluster_, namespace_name, /*schema_name*/ "", kTableNameRename))));
  ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));

  // Safe time batch should be empty now.
  auto safe_time_batch_after_resume = ASSERT_RESULT(get_and_verify_safe_time_batch(
      /*expected_size=*/0, /*expected_has_apply_safe_time=*/false));

  // We only start bumping the safe time after the restart. Each of the 5 DDLs should have had the
  // safe time bumped to its commit time. Count distinct commit times since the first 3 may be
  // bumped again: after the restart we process the batch in replicated_ddls but do not update the
  // checkpoint, so the next GetChanges returns those 3 DDLs again along with the 2 new ones.
  ASSERT_EQ(bumped_commit_times.size(), 5);
}

TEST_F(XClusterDDLReplicationTest, IncrementalSafeTimeBumpDropColumn) {
  const auto kTableName = "drop_col_test";
  ASSERT_OK(SetUpClustersAndReplication());

  SyncPoint::GetInstance()->LoadDependency(
      {{.predecessor = "XClusterDDLQueueHandler::DdlQueueSafeTimeBumped",
        .successor = "XClusterDDLReplicationTest::WaitForIncrementalSafeTimeBump"}});

  // Setup the test table, create table with multiple columns and insert data.
  ASSERT_OK(
      producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key, a int)", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 1000) as i", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Fail incremental safe time bump - safe time should not advance but we
  // will still replicate the following DROP COLUMN on the target.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump) = true;
  StringWaiterLogSink fail_before_bump_log(
      "Failing due to xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump");

  // Drop a column and insert more data.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 DROP COLUMN a", kTableName));
  const auto producer_rows_after_drop = ASSERT_RESULT(
      producer_conn_->FetchAllAsString(Format("SELECT * FROM $0 ORDER BY key", kTableName)));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1001, 2000) as i", kTableName));
  // Wait for the DROP COLUMN to run on the target and hit the failure.
  ASSERT_OK(fail_before_bump_log.WaitFor(kTimeout));
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Selects at this point should still work, and should still see the old column.
  // TODO(#27071) Switch to select * once we have better fencing. Today we would get the first
  // column and nulls for the second column since we use the new schema.
  auto consumer_rows = ASSERT_RESULT(
      consumer_conn_->FetchAllAsString(Format("SELECT key FROM $0 ORDER BY key", kTableName)));
  ASSERT_EQ(producer_rows_after_drop, consumer_rows);

  // Get the current safe time on the target.

  // Allow incremental safe time bumps. But don't allow the batch to fully complete.
  SyncPoint::GetInstance()->EnableProcessing();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = true;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump) = false;
  // Wait for safe time to bump up incrementally.
  TEST_SYNC_POINT("XClusterDDLReplicationTest::WaitForIncrementalSafeTimeBump");
  // Reads at this point should no longer see the new column.
  consumer_rows = ASSERT_RESULT(
      consumer_conn_->FetchAllAsString(Format("SELECT * FROM $0 ORDER BY key", kTableName)));
  ASSERT_EQ(producer_rows_after_drop, consumer_rows);

  // Fully resume replication and check that the data is correct.
  SyncPoint::GetInstance()->DisableProcessing();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
}

// Regression test for #31395. When a batch fails partway through, the safe time has already been
// bumped past the processed commit times, so the target can compact away their history. Retries
// must skip those commit times instead of reading ddl_queue at them.
TEST_F(XClusterDDLReplicationTest, RetryPartialBatchAfterHistoryCutoff) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  const auto namespace_id = ASSERT_RESULT(GetNamespaceId(consumer_client()));

  // Keep the failing DDL retrying quickly for the whole test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_failure_delay_exponent) = 10;

  // Fail the third DDL of the batch, once the first two have run and the safe time has been bumped
  // past them.
  std::atomic<int> ddl_queue_safe_time_bumps{0};
  SyncPoint::GetInstance()->SetCallBack(
      "XClusterDDLQueueHandler::DdlQueueSafeTimeBumped", [&ddl_queue_safe_time_bumps](void*) {
        if (++ddl_queue_safe_time_bumps == 2) {
          ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
        }
      });
  SyncPoint::GetInstance()->EnableProcessing();
  auto sync_point_cleanup = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  // Pause replication so that all three DDLs land in the same batch.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/false));
  const std::vector<TableName> table_names = {"table_1", "table_2"};
  for (const auto& table_name : table_names) {
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", table_name));
    ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", table_name));
  }
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN v int", table_names[0]));

  // Ensure we have all 3 commit_times in the batch.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));
  xcluster::SafeTimeBatch safe_time_batch;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        safe_time_batch = VERIFY_RESULT(FetchSafeTimeBatchFromReplicatedDdls());
        return safe_time_batch.commit_times.size() == 3 && safe_time_batch.IsComplete();
      },
      kTimeout, "Wait for the DDL batch to be persisted"));
  ASSERT_GE(safe_time_batch.apply_safe_time, *safe_time_batch.commit_times.rbegin());
  const auto first_commit_time = *safe_time_batch.commit_times.begin();

  // Run the batch: the first two DDLs succeed and the third fails.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ASSERT_OK(WaitForSafeTime(namespace_id, first_commit_time));

  // Move the history cutoff up to the published safe time, which is past the first commit time.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ASSERT_OK(consumer_cluster()->CompactTablets());

  // Wait for two failures so that at least one attempt started after the compaction.
  StringWaiterLogSink failed_ddl_log_sink("Failed DDL operation as requested");
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return failed_ddl_log_sink.GetEventCount() >= 2; }, kTimeout,
      "Wait for the failing DDL to be retried"));

  // Let the third DDL through and verify the batch completes without hitting kSnapshotTooOld error.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(table_names));
  ASSERT_TRUE(ASSERT_RESULT(FetchSafeTimeBatchFromReplicatedDdls()).commit_times.empty());
}

TEST_F(XClusterDDLReplicationTest, SingleDDLQueueHandler) {
  // Test that the advisory lock prevents multiple DDL queue handlers from processing DDLs
  // concurrently, even when the ddl_queue tablet steps down and creates new handlers.
  const auto kTableName = "test_table";

  // Using rf3 to test ddl_queue stepdowns. Can't run any DDLs that use xcluster_context however.
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.replication_factor = 3;
  ASSERT_OK(SetUpClusters(params));

  // Create initial tables.
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));
  ASSERT_OK(consumer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));

  // Don't cache the connection until after we finish setting up replication.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_cache_connection) = false;

  // Setup replication.
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Use a syncpoint to block the first DDL queue handler.
  std::atomic<int> sync_point_count = 0;
  SyncPoint::GetInstance()->SetCallBack(
      "XClusterDDLQueueHandler::AdvisoryLockAcquired",
      [&sync_point_count](void*) { sync_point_count++; });
  SyncPoint::GetInstance()->LoadDependency(
      {{.predecessor = "XClusterDDLReplicationTest::ResumeDDLQueueHandler",
        .successor = "XClusterDDLQueueHandler::AdvisoryLockAcquired"}});
  SyncPoint::GetInstance()->EnableProcessing();

  // Wait for a handler to create a fresh connection, acquire the advisory lock and block at the
  // sync point.
  ASSERT_OK(WaitFor(
      [&sync_point_count] { return sync_point_count.load() == 1; }, kTimeout,
      "DDL queue handler to acquire advisory lock and block"));

  // Now that a handler is holding the advisory lock, we can cache the connection so the lock is
  // held across the ddl_queue tablet stepdown below.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_cache_connection) = true;

  // Run some DDLs on the producer (don't run anything that uses xcluster_context as this is rf3).
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN a text", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN b text", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 DROP COLUMN a", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 'test')", kTableName));

  // Regular replication should make progress, but ddl_queue should be stuck.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());
  ASSERT_EQ(sync_point_count.load(), 1);

  // Step down the ddl_queue tablet.
  ASSERT_OK(StepDownDdlQueueTablet(consumer_cluster_));

  // Replication should still be stuck, even with a new queue handler.
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());
  ASSERT_EQ(sync_point_count.load(), 1);  // The new poller should not have tried to process queue.

  // Resume the ddl_queue handler.
  TEST_SYNC_POINT("XClusterDDLReplicationTest::ResumeDDLQueueHandler");

  // Replication should resume.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
}

// #33736: moving the ddl_queue leader during a DDL batch must not block the old leader's consumer.
TEST_F(XClusterDDLReplicationTest, DDLQueueLeaderMoveDuringDDLBatch) {
  const auto kTableName = "test_table";

  // Using rf3 to move the ddl_queue leader between tservers.
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.replication_factor = 3;
  ASSERT_OK(SetUpClusters(params));
  // The test moves the ddl_queue leader itself, keep the load balancer from moving it back.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));
  ASSERT_OK(consumer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));

  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto ddl_queue_table = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, xcluster::kDDLQueuePgSchemaName,
      xcluster::kDDLQueueTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(
      consumer_cluster_.client_->GetTabletsFromTableId(ddl_queue_table.table_id(), 1, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  const auto ddl_queue_tablet_id = tablets[0].tablet_id();

  auto get_ddl_queue_poller = [&ddl_queue_tablet_id](tserver::TabletServer* tserver)
      -> std::shared_ptr<tserver::XClusterPoller> {
    auto* xcluster_consumer = tserver->GetXClusterConsumer();
    if (!xcluster_consumer) {
      return nullptr;
    }
    for (const auto& poller : xcluster_consumer->TEST_ListPollers()) {
      if (poller->GetConsumerTabletInfo().tablet_id == ddl_queue_tablet_id) {
        return poller;
      }
    }
    return nullptr;
  };

  const auto old_leader_peer =
      ASSERT_RESULT(GetLeaderPeerForTablet(consumer_cluster(), ddl_queue_tablet_id));
  const auto old_leader_uuid = old_leader_peer->permanent_uuid();
  tserver::TabletServer* old_leader_tserver = nullptr;
  std::string new_leader_uuid;
  for (const auto& mini_tserver : consumer_cluster()->mini_tablet_servers()) {
    if (mini_tserver->server()->permanent_uuid() == old_leader_uuid) {
      old_leader_tserver = mini_tserver->server();
    } else if (new_leader_uuid.empty()) {
      new_leader_uuid = mini_tserver->server()->permanent_uuid();
    }
  }
  ASSERT_NE(old_leader_tserver, nullptr);
  ASSERT_FALSE(new_leader_uuid.empty());

  int64_t old_leader_term = 0;
  ASSERT_OK(LoggedWaitFor(
      [&] {
        auto poller = get_ddl_queue_poller(old_leader_tserver);
        if (!poller) {
          return false;
        }
        old_leader_term = poller->GetLeaderTerm();
        return true;
      },
      kTimeout, "Wait for the ddl_queue poller on the old leader"));

  // Block the handler right after it executes the first DDL of the batch.
  auto& sync_point = *SyncPoint::GetInstance();
  auto sync_point_cleanup = ScopeExit([&sync_point] {
    sync_point.DisableProcessing();
    sync_point.ClearAllCallBacks();
  });
  std::atomic<int> ddl_processed_count{0};
  sync_point.SetCallBack(
      "XClusterDDLQueueHandler::DDLQueryProcessed", [&ddl_processed_count](void*) {
        if (ddl_processed_count.fetch_add(1) == 0) {
          TEST_SYNC_POINT("DDLQueueLeaderMoveDuringDDLBatch::FirstDDLProcessed");
        }
      });
  sync_point.LoadDependency(
      {{.predecessor = "DDLQueueLeaderMoveDuringDDLBatch::Continue",
        .successor = "DDLQueueLeaderMoveDuringDDLBatch::FirstDDLProcessed"}});
  sync_point.EnableProcessing();

  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN a text", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN b text", kTableName));
  ASSERT_OK(LoggedWaitFor(
      [&ddl_processed_count] { return ddl_processed_count.load() >= 1; }, kTimeout,
      "Wait for the handler to execute the first DDL"));

  // Move the leader away while the handler is blocked. The old poller is dropped.
  ASSERT_OK(TransferLeadership(consumer_cluster(), ddl_queue_tablet_id, new_leader_uuid));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        auto poller = get_ddl_queue_poller(old_leader_tserver);
        return !poller || poller->GetLeaderTerm() > old_leader_term;
      },
      kTimeout, "Wait for the old ddl_queue poller to be removed"));

  // Move the leader back. The old leader must start a new poller while the old one is still busy.
  ASSERT_OK(TransferLeadership(consumer_cluster(), ddl_queue_tablet_id, old_leader_uuid));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        auto poller = get_ddl_queue_poller(old_leader_tserver);
        return poller && poller->GetLeaderTerm() > old_leader_term;
      },
      kTimeout, "Wait for a new ddl_queue poller on the old leader"));
  // The new pollers could not get the advisory lock, so only the old handler ran any DDL.
  ASSERT_EQ(ddl_processed_count.load(), 1);

  // Release the old handler; the new poller takes over once the advisory lock is freed.
  TEST_SYNC_POINT("DDLQueueLeaderMoveDuringDDLBatch::Continue");
  sync_point.DisableProcessing();
  sync_point.ClearAllCallBacks();

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTableColumns({kTableName})), 3);
}

TEST_F(XClusterDDLReplicationTest, HandleEarlierApplySafeTime) {
  // Always set the apply safe time 5000 ms earlier. This is to verify the case where the ddl_queue
  // gets an apply_safe_time that is greater than some of its commit times.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_producer_modify_sent_apply_safe_time_ms) = -5000;

  const auto kTableName = "initial_table";
  ASSERT_OK(SetUpClustersAndReplication());


  // Batch some DDLs together.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute("CREATE TYPE enum1 AS ENUM ('a','b');"));
  ASSERT_OK(producer_conn_->Execute("CREATE TYPE enum2 AS ENUM ('c','d');"));
  ASSERT_OK(producer_conn_->Execute("CREATE TYPE enum3 AS ENUM ('e','f');"));
  ASSERT_OK(producer_conn_->Execute("CREATE TYPE enum4 AS ENUM ('g','h');"));
  ASSERT_OK(producer_conn_->Execute("CREATE TYPE enum5 AS ENUM ('i','j');"));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int primary key)", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;

  // Run some additional DMLs/DDLs to verify.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1, 100) as i", kTableName));
  ASSERT_OK(
      producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN a enum1 DEFAULT 'a'", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(101, 200) as i", kTableName));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
}

TEST_F(XClusterDDLReplicationSwitchoverTest, SwitchoverWithWorkload) {
  // Set up replication from A to B.
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(ValidateReplicationRole(*cluster_A_, "source"));
  ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

  // Create a table and write some rows, ensure that replication is setup correctly.
  uint32_t num_rows_written = 0;
  const auto kNumRecordsPerBatch = 10;
  auto table_name = ASSERT_RESULT(CreateYsqlTable(/*idx=*/1, /*num_tablets=*/3, cluster_A_));
  InsertRowsIntoProducerTableAndVerifyConsumer(
      table_name, num_rows_written, num_rows_written + kNumRecordsPerBatch);
  num_rows_written += kNumRecordsPerBatch;

  LOG(INFO) << "===== Beginning switchover: checkpoint B";
  SetReplicationDirection(ReplicationDirection::BToA);
  ASSERT_OK(CheckpointReplicationGroup(
      kBackwardsReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  // B should still have the target role.
  ASSERT_OK(ValidateReplicationRole(*cluster_A_, "source"));
  ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

  LOG(INFO) << "===== Switchover: test writes after checkpoint";
  SetReplicationDirection(ReplicationDirection::AToB);
  // Write to A should succeed and be replicated.
  InsertRowsIntoProducerTableAndVerifyConsumer(
      table_name, num_rows_written, num_rows_written + kNumRecordsPerBatch);
  num_rows_written += kNumRecordsPerBatch;
  // B should still disallow writes as it is still a target.
  ASSERT_NOK_STR_CONTAINS(
      WriteWorkload(num_rows_written, num_rows_written + 1, cluster_B_, table_name),
      "Data modification is forbidden");

  LOG(INFO) << "===== Switchover: set up replication from B to A";
  SetReplicationDirection(ReplicationDirection::BToA);
  ASSERT_OK(CreateReplicationFromCheckpoint(
      cluster_A_->mini_cluster_->GetMasterAddresses(), kBackwardsReplicationGroupId));
  // Both sides should now be targets and disallow writes.
  ASSERT_OK(ValidateReplicationRole(*cluster_A_, "target"));
  ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));
  ASSERT_NOK_STR_CONTAINS(
      WriteWorkload(num_rows_written, num_rows_written + 1, cluster_A_, table_name),
      "Data modification is forbidden");
  ASSERT_NOK_STR_CONTAINS(
      WriteWorkload(num_rows_written, num_rows_written + 1, cluster_B_, table_name),
      "Data modification is forbidden");

  LOG(INFO) << "===== Continuing switchover: drop replication from A to B";
  SetReplicationDirection(ReplicationDirection::AToB);
  ASSERT_OK(DeleteOutboundReplicationGroup());

  LOG(INFO) << "===== Finishing switchover: wait for B to no longer be in readonly mode";
  SetReplicationDirection(ReplicationDirection::BToA);
  const auto namespace_id = ASSERT_RESULT(GetNamespaceId(producer_client()));
  ASSERT_OK(WaitForReadOnlyModeOnAllTServers(namespace_id, /*is_read_only=*/false, cluster_B_));
  ASSERT_OK(WaitForNotAutomaticTargetOnAllTServers(namespace_id, cluster_B_));

  LOG(INFO) << "===== Switchover done";
  // Roles should match the new switchover state.
  ASSERT_OK(ValidateReplicationRole(*cluster_A_, "target"));
  ASSERT_OK(ValidateReplicationRole(*cluster_B_, "source"));

  // Ensure writes from B->A are now allowed and are replicated.
  SetReplicationDirection(ReplicationDirection::BToA);
  auto cluster_b_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
      cluster_B_, table_name.namespace_name(), table_name.pgschema_name(),
      table_name.table_name()))));
  InsertRowsIntoProducerTableAndVerifyConsumer(
      cluster_b_table->name(), num_rows_written, num_rows_written + kNumRecordsPerBatch,
      kBackwardsReplicationGroupId);
  // Writes on A should be blocked.
  ASSERT_NOK_STR_CONTAINS(
      WriteWorkload(num_rows_written, num_rows_written + 1, cluster_A_, table_name),
      "Data modification is forbidden");
}

TEST_F(XClusterDDLReplicationSwitchoverTest, SwitchoverWithPendingDDL) {
  // Set up replication from A to B.
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(ValidateReplicationRole(*cluster_A_, "source"));
  ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

  {
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE my_table (f INT)"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    // Pause replication and perform additional DDLs to add some pending DDLs to the queue.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
    ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE my_table RENAME TO my_table2"));
    // TODO(#26028): Also handle create/drop table here, those need additional handling of the
    // outbound replication group state.
  }

  {
    LOG(INFO) << "===== Beginning switchover: checkpoint B";
    SetReplicationDirection(ReplicationDirection::BToA);
    ASSERT_OK(CheckpointReplicationGroup(
        kBackwardsReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    // B should still have the target role.
    ASSERT_OK(ValidateReplicationRole(*cluster_A_, "source"));
    ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

    // This should fail since the schemas are not in sync.
    LOG(INFO) << "===== Switchover: fail to create replication from B to A";
    SetReplicationDirection(ReplicationDirection::BToA);
    ASSERT_NOK_STR_CONTAINS(
        CreateReplicationFromCheckpoint(
            cluster_A_->mini_cluster_->GetMasterAddresses(), kBackwardsReplicationGroupId),
        "Could not find matching table");
    // Note that A will get marked as a target at this point.
    // TODO(#26160): reset A back to a source on replication failure.
    // TODO(mlillibridge): Add a call to wait for heartbeats to create replication from checkpoint
    // code once that call is available.
    std::this_thread::sleep_for(30s);
    ASSERT_OK(ValidateReplicationRole(*cluster_A_, "target"));
    ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

    LOG(INFO) << "===== Switchover: unpause and wait for replication to catch up";
    SetReplicationDirection(ReplicationDirection::AToB);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    LOG(INFO) << "===== Switchover: set up replication from B to A";
    SetReplicationDirection(ReplicationDirection::BToA);
    ASSERT_OK(CreateReplicationFromCheckpoint(
        cluster_A_->mini_cluster_->GetMasterAddresses(), kBackwardsReplicationGroupId));
    // Both sides should be targets.
    ASSERT_OK(ValidateReplicationRole(*cluster_A_, "target"));
    ASSERT_OK(ValidateReplicationRole(*cluster_B_, "target"));

    LOG(INFO) << "===== Continuing switchover: drop replication from A to B";
    SetReplicationDirection(ReplicationDirection::AToB);
    ASSERT_OK(DeleteOutboundReplicationGroup());

    LOG(INFO) << "===== Finishing switchover: wait for B to no longer be in readonly mode";
    SetReplicationDirection(ReplicationDirection::BToA);
    const auto namespace_id = ASSERT_RESULT(GetNamespaceId(producer_client()));
    ASSERT_OK(WaitForReadOnlyModeOnAllTServers(namespace_id, /*is_read_only=*/false, cluster_B_));
    ASSERT_OK(WaitForNotAutomaticTargetOnAllTServers(namespace_id, cluster_B_));

    LOG(INFO) << "===== Switchover done";
    // Roles should match the new switchover state.
    ASSERT_OK(ValidateReplicationRole(*cluster_A_, "target"));
    ASSERT_OK(ValidateReplicationRole(*cluster_B_, "source"));
  }

  // Create a new table on B and ensure that it is replicated to A.
  {
    SetReplicationDirection(ReplicationDirection::BToA);
    auto conn = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE my_table3 (f INT)"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }

  // Verify that both sides have the same tables.
  const auto fetch_tables_query =
      "SELECT relname FROM pg_class WHERE relname LIKE '%my_table%' ORDER BY relname ASC;";
  std::string a_result, b_result;
  {
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    a_result = ASSERT_RESULT(conn.FetchAllAsString(fetch_tables_query, ", ", "\n"));
    LOG(INFO) << "tables on A:\n" << a_result;
  }
  {
    auto conn = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));
    b_result = ASSERT_RESULT(conn.FetchAllAsString(fetch_tables_query, ", ", "\n"));
    LOG(INFO) << "tables on B:\n" << b_result;
  }
  ASSERT_EQ(a_result, b_result);
}

TEST_F(XClusterDDLReplicationSwitchoverTest, SwitchoverWithPendingSequenceBump) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_minval) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_docdb_log_write_batches) = true;

  const int kInitialSequenceValue = 7777700;

  // Set up replication from A to B.
  ASSERT_OK(SetUpClustersAndReplication());

  // Create a sequence on A, let its creation replicate then bump it
  // 10 times but do not let the bumps replicate via pausing
  // replication.
  {
    auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(
        conn_A.ExecuteFormat("CREATE SEQUENCE my_sequence START WITH $0;", kInitialSequenceValue));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    ASSERT_OK(ToggleUniverseReplication(
        consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/false));

    // Consume 10 sequence values, bumping last_value to kInitialSequenceValue+9 on producer.
    for (int i = 0; i < 10; i++) {
      ASSERT_OK(conn_A.FetchRowAsString("SELECT pg_catalog.nextval('my_sequence');"));
    }
  }

  // Switch the replication direction unpausing the replication and
  // letting the bumps through in the middle.
  {
    LOG(INFO) << "===== Beginning switchover: checkpoint B";
    SetReplicationDirection(ReplicationDirection::BToA);
    ASSERT_OK(CheckpointReplicationGroup(
        kBackwardsReplicationGroupId, /*require_no_bootstrap_needed=*/false));

    LOG(INFO) << "===== Switchover: set up replication from B to A";
    SetReplicationDirection(ReplicationDirection::BToA);
    ASSERT_OK(CreateReplicationFromCheckpoint(
        cluster_A_->mini_cluster_->GetMasterAddresses(), kBackwardsReplicationGroupId));

    LOG(INFO) << "===== Resuming replication from A to B";
    SetReplicationDirection(ReplicationDirection::AToB);
    ASSERT_OK(ToggleUniverseReplication(
        consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));

    LOG(INFO) << "===== Continuing switchover: drop replication from A to B";
    SetReplicationDirection(ReplicationDirection::AToB);
    ASSERT_OK(DeleteOutboundReplicationGroup());

    LOG(INFO) << "===== Finishing switchover: wait for B to no longer be in readonly mode";
    SetReplicationDirection(ReplicationDirection::BToA);
    const auto namespace_id = ASSERT_RESULT(GetNamespaceId(producer_client()));
    ASSERT_OK(WaitForReadOnlyModeOnAllTServers(namespace_id, /*is_read_only=*/false, cluster_B_));
    ASSERT_OK(WaitForNotAutomaticTargetOnAllTServers(namespace_id, cluster_B_));

    LOG(INFO) << "===== Switchover done";
  }

  // Finally verify that the bumps were not lost.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  {
    auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    auto final = ASSERT_RESULT(conn_A.FetchRow<int64_t>("SELECT last_value FROM my_sequence;"));
    EXPECT_EQ(final, kInitialSequenceValue + 9);
  }
  {
    auto conn_B = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));
    auto final = ASSERT_RESULT(conn_B.FetchRow<int64_t>("SELECT last_value FROM my_sequence;"));
    EXPECT_EQ(final, kInitialSequenceValue + 9);
  }
}

// After A fills the TServer sequence cache, switchover to B, advance the sequence on B past A's
// cached range, then switchover back to A. Becoming primary again must invalidate A's stale
// server-side cache so nextval() continues past B's values rather than replaying the old range.
TEST_F(XClusterDDLReplicationSwitchoverTest, SwitchoverInvalidatesServerSequenceCache) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_method) = "server";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_minval) = 100;

  const int64_t kInitialSequenceValue = 5000;
  ASSERT_OK(SetUpClustersAndReplication());
  {
    auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn_A.ExecuteFormat(
        "CREATE SEQUENCE my_sequence START WITH $0;", kInitialSequenceValue));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    // Fetch one value; with server cache this also caches a block of 100 on A's TServer.
    auto first = ASSERT_RESULT(conn_A.FetchRow<int64_t>("SELECT nextval('my_sequence')"));
    ASSERT_EQ(first, kInitialSequenceValue);
  }

  ASSERT_OK(Switchover());
  int64_t last_on_b = 0;
  {
    auto conn_B = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));
    // Advance past the range still held in A's TServer cache (values after the first nextval).
    for (int i = 0; i < 150; i++) {
      last_on_b = ASSERT_RESULT(conn_B.FetchRow<int64_t>("SELECT nextval('my_sequence')"));
    }
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(SwitchoverBack());
  {
    auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    auto next_on_a = ASSERT_RESULT(conn_A.FetchRow<int64_t>("SELECT nextval('my_sequence')"));
    // Without invalidate, A would return a stale cached value below last_on_b.
    LOG(INFO) << "next_on_a=" << next_on_a << " last_on_b=" << last_on_b;
    ASSERT_GT(next_on_a, last_on_b);
  }
}

TEST_F(XClusterDDLReplicationSwitchoverTest, SwitchoverBumpsAboveUsedOids) {
  // To understand this test, it helps to picture the result of A->B replication before we do a
  // switchover.  The following is an example of the OID spaces of A and B for one database after A
  // has allocated three OIDs we don't care about preserving (the Ns) and one OID we do care about
  // preserving (P).  The [OID ptr]'s indicate where the next OID would be allocated in each space
  // modulo we skip OIDs already in use in that space on that universe.
  //
  // In particular, the next normal space OID that will be allocated on B is the one marked (*),
  // which conflicts with an OID already in use in cluster A.  While not a problem while B is a
  // target (targets only allocate in the secondary space), this will be a problem if we switch the
  // replication direction so B is now the source.
  //
  // Accordingly, xCluster is designed to bump up B's normal space [OID ptr] to after A's normal
  // space [OID ptr] as part of doing switchover; this test attempts to verify that that
  // successfully avoids the OID conflict problem described above.
  //
  //           A:                  B:
  //  Normal:
  //           N                [OID ptr] (*)
  //           N
  //           P                   P
  //           N
  //         [OID ptr]
  //
  //  Secondary:
  //         [OID ptr]             N
  //                               N
  //                               N
  //                            [OID ptr]

  // Limit how many OIDs we cache at a time so cache flushing doesn't consume too many OIDs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_oid_cache_prefetch_size) = 1;

  // Set up replication from A to B.
  ASSERT_OK(SetUpClustersAndReplication());

  // Log information about OID reservations; search logs for (case insensitive) "reserve".
  google::SetVLOGLevel("catalog_manager*", 2);
  google::SetVLOGLevel("pg_client_service*", 2);

  // Use up a lot of pg_class OIDs in the normal OIDs space on A; we are using views here because
  // those are faster to create than tables when using xCluster.  These will be allocated on B in
  // the secondary space because it is a target.  We create several times more than the number of
  // OIDs cached to ensure cache flushing alone doesn't pass this test.
  uint32_t highest_normal_oid_used = 0;
  {
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE my_table (f INT)"));
    for (uint32_t i = 0; i < FLAGS_ysql_oid_cache_prefetch_size * 10; i++) {
      ASSERT_OK(conn.ExecuteFormat("CREATE VIEW my_view_$0 AS SELECT f FROM my_table", i));
    }
    // As a simplification here, we are ignoring OIDs of kinds other than pg_class.
    highest_normal_oid_used = ASSERT_RESULT(
        conn.FetchRow<pgwrapper::PGOid>("SELECT oid FROM pg_class ORDER BY oid DESC LIMIT 1"));
    LOG(INFO) << "Highest normal OID in use in universe A: " << highest_normal_oid_used;
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(Switchover());

  // Attempt to allocate pg_class OIDs on B in the normal space that we will want to preserve and
  // thus use the same OIDs on A.
  //
  // This will fail if the normal space OID counter on B was not bumped above the highest OID
  // already used in the normal space on A.  (Otherwise, the OID that B picks may already be in use
  // on A.)
  //
  // Note that the OID cache flush from switching OID allocation spaces itself will bump the OID
  // counter by the size of the OID cache; we require more bumping than that to make sure this test
  // is not passed just by the flushing.
  {
    auto conn = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));
    for (int i = 0; i < 20; i++) {
      ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE my_sequence_$0", i));
    }

    uint32_t my_sequence_0_oid = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
        "SELECT oid FROM pg_class WHERE pg_class.relname = 'my_sequence_0'"));
    LOG(INFO) << "my_sequence_0's OID: " << my_sequence_0_oid;
    ASSERT_GT(my_sequence_0_oid, highest_normal_oid_used);
  }

  SetReplicationDirection(ReplicationDirection::BToA);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
}

TEST_F(XClusterDDLReplicationSwitchoverTest, PgCron) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_pg_cron) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) = "cron.yb_job_list_refresh_interval=10";

  ASSERT_OK(SetUpClusters());
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE cluster_name (name text)"));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE cron_table (a text)"));
    RETURN_NOT_OK(conn.Execute("CREATE EXTENSION pg_cron"));
    return Status::OK();
  }));
  auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
  auto conn_B = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));

  // Insert different data in each cluster so that the test can distinguish which cluster
  // the cron job is running on.
  ASSERT_OK(conn_A.Execute("INSERT INTO cluster_name VALUES ('A')"));
  ASSERT_OK(conn_B.Execute("INSERT INTO cluster_name VALUES ('B')"));

  // Set up replication from A to B.
  // require_no_bootstrap_needed is set to false since we have tables with data.
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());

  int sync_point_instance_count = 0;
  auto sync_point_instance = yb::SyncPoint::GetInstance();
  sync_point_instance->SetCallBack(
      "WriteDetectedOnXClusterReadOnlyModeTarget", [&](void*) { sync_point_instance_count++; });
  sync_point_instance->EnableProcessing();

  // Set up a cron job that inserts the cluster name into cron_table every second.
  ASSERT_OK(
      conn_A.Fetch("SELECT cron.schedule('1 second', 'INSERT INTO cron_table (SELECT name "
                   "FROM cluster_name)')"));

  auto get_row_count = [&](pgwrapper::PGConn& conn,
                           const std::string& cluster_name) -> Result<uint64_t> {
    return conn.FetchRow<pgwrapper::PGUint64>(
        Format("SELECT COUNT(*) FROM cron_table WHERE a = '$0'", cluster_name));
  };
  // A job in flight on A when switchover makes A a target is expectedly marked failed; ignore
  // that.  Either pg_cron notices the role change first ("pg_cron leader changed"), or A refuses
  // the job's write and/or the launcher's next write about the run, so B's pg_cron marks the run
  // failed once it becomes leader ("server restarted").
  auto get_failed_runs = [&](pgwrapper::PGConn& conn) -> Result<uint64_t> {
    return conn.FetchRow<pgwrapper::PGUint64>(
        "SELECT COUNT(*) FROM cron.job_run_details WHERE status = 'failed' "
        "AND return_message NOT IN ('pg_cron leader changed', 'server restarted')");
  };

  SleepFor(30s);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // We should have at least 10 successful runs on the A cluster, and none from the B cluster.
  auto row_count = ASSERT_RESULT(get_row_count(conn_B, "A"));
  ASSERT_GE(row_count, 10);
  row_count = ASSERT_RESULT(get_row_count(conn_B, "B"));
  ASSERT_EQ(row_count, 0);
  auto failed_runs = ASSERT_RESULT(get_failed_runs(conn_B));
  ASSERT_EQ(failed_runs, 0);

  ASSERT_OK(Switchover());
  const auto a_row_count = ASSERT_RESULT(get_row_count(conn_B, "A"));

  SleepFor(30s);
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  row_count = ASSERT_RESULT(get_row_count(conn_A, "B"));
  ASSERT_GT(row_count, 10);
  // A row count should not change anymore.
  row_count = ASSERT_RESULT(get_row_count(conn_A, "A"));
  ASSERT_EQ(row_count, a_row_count);
  failed_runs = ASSERT_RESULT(get_failed_runs(conn_A));
  ASSERT_EQ(failed_runs, 0);

  // A run in flight on A when it becomes a target may have its write and/or the launcher's next
  // bookkeeping write refused (the launcher exits on that refusal), but A must not keep retrying.
  ASSERT_LE(sync_point_instance_count, 2);
}

using XClusterDDLReplicationFailoverTest = XClusterDDLReplicationSwitchoverTest;

YB_DEFINE_ENUM(FailoverMethod, (kManualWithPITR)(kOnDemandSnapshot));

class XClusterDDLReplicationFailoverParamTest
    : public XClusterDDLReplicationSwitchoverTest,
      public testing::WithParamInterface<FailoverMethod> {
 public:
  Status MaybeEnablePITR() {
    if (GetParam() == FailoverMethod::kManualWithPITR) {
      return EnablePITROnClusters();
    }
    return Status::OK();
  }

  Status PerformFailover() {
    auto namespace_id_B =
        VERIFY_RESULT(XClusterTestUtils::GetNamespaceId(*cluster_B_->client_, namespace_name));

    if (GetParam() == FailoverMethod::kOnDemandSnapshot) {
      LOG(INFO) << "===== Failover via on-demand snapshot";
      RETURN_NOT_OK(XClusterFailover(kReplicationGroupId));
      RETURN_NOT_OK(WaitForReadOnlyModeOnAllTServers(
          namespace_id_B, /*is_read_only=*/false, &consumer_cluster_));
      return VerifyUniverseReplicationDeleted(
          consumer_cluster_.mini_cluster_.get(), consumer_client(), kReplicationGroupId,
          kRpcTimeout * 1000);
    }

    LOG(INFO) << "===== Failover via manual PITR: pausing replication";
    RETURN_NOT_OK(ToggleUniverseReplication(
        consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/false));

    auto safe_time = VERIFY_RESULT(GetXClusterSafeTime());
    LOG(INFO) << "===== Failover via manual PITR: restoring B to safe time " << safe_time;
    RETURN_NOT_OK(PerformPITROnConsumerCluster(safe_time));

    LOG(INFO) << "===== Failover via manual PITR: deleting replication";
    RETURN_NOT_OK(DeleteUniverseReplication(
        kReplicationGroupId, consumer_client(), consumer_cluster_.mini_cluster_.get()));
    return WaitForInValidSafeTimeOnAllTServers(namespace_id_B);
  }
};

INSTANTIATE_TEST_SUITE_P(
    FailoverMethod, XClusterDDLReplicationFailoverParamTest,
    ::testing::Values(FailoverMethod::kManualWithPITR, FailoverMethod::kOnDemandSnapshot));

TEST_P(XClusterDDLReplicationFailoverParamTest, FailoverWithPendingAlterDDLs) {
  ASSERT_OK(SetUpClustersAndReplication());

  auto& sync_point = *SyncPoint::GetInstance();
  sync_point.LoadDependency(
      {{.predecessor = "XClusterDDLQueueHandler::DDLQueryProcessed",
        .successor = "FailoverWithPendingAlterDDLs::WaitForDDLToExecute"}});

  ASSERT_OK(MaybeEnablePITR());

  auto ddl_queue_table_A = ASSERT_RESULT(GetYsqlTable(
      cluster_A_, namespace_name, xcluster::kDDLQueuePgSchemaName, xcluster::kDDLQueueTableName));

  LOG(INFO) << "===== Create table and write rows";
  auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
  ASSERT_OK(conn_A.ExecuteFormat("CREATE TABLE my_table (key int primary key)"));
  ASSERT_OK(
      conn_A.ExecuteFormat("INSERT INTO my_table SELECT i FROM generate_series(1, 100) as i"));
  const auto initial_data =
      ASSERT_RESULT(conn_A.FetchAllAsString("SELECT * FROM my_table ORDER BY key"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  LOG(INFO) << "===== Pausing DDL queue poller";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) =
      ddl_queue_table_A.table_id();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  // Wait for inflight GetChanges calls to complete.
  SleepFor(3s);

  LOG(INFO) << "===== Running some more DDLs to add pending DDLs to the queue";
  ASSERT_OK(conn_A.ExecuteFormat("ALTER TABLE my_table RENAME TO my_table2"));
  ASSERT_OK(conn_A.ExecuteFormat("CREATE TYPE my_enum AS ENUM ('a', 'b')"));
  ASSERT_OK(conn_A.ExecuteFormat("ALTER TABLE my_table2 ADD COLUMN a my_enum DEFAULT 'a'"));

  ASSERT_OK(conn_A.ExecuteFormat(
      "INSERT INTO my_table2 SELECT i,'b' FROM generate_series(101, 200) as i"));

  LOG(INFO) << "===== Resuming DDL queue poller";
  sync_point.EnableProcessing();
  // We will only process the first DDL in the batch (rename) then fail before running the rest.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump) = true;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";

  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  TEST_SYNC_POINT("FailoverWithPendingAlterDDLs::WaitForDDLToExecute");
  sync_point.DisableProcessing();

  ASSERT_OK(PerformFailover());

  LOG(INFO) << "===== Verifying table on B";
  auto conn_B = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));

  ASSERT_NOK_STR_CONTAINS(
      conn_B.FetchAllAsString("SELECT * FROM my_table ORDER BY key"), "does not exist");

  auto result = ASSERT_RESULT(conn_B.FetchAllAsString("SELECT * FROM my_table2 ORDER BY key"));

  ASSERT_EQ(initial_data, result);
}

TEST_F(XClusterDDLReplicationFailoverTest, ColocatedFailoverWithPendingCreate) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  // Increase the retention interval to ensure nothing is cleaned up early.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 100 * 60 * 60;

  auto conn_A = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
  auto conn_B = ASSERT_RESULT(cluster_B_->ConnectToDB(namespace_name));

  // Create one table with data and ensure it is replicated.
  ASSERT_OK(conn_A.ExecuteFormat("CREATE TABLE my_table (key int primary key)"));
  ASSERT_OK(
      conn_A.ExecuteFormat("INSERT INTO my_table SELECT i FROM generate_series(1, 100) as i"));
  const auto initial_data =
      ASSERT_RESULT(conn_A.FetchAllAsString("SELECT * FROM my_table ORDER BY key"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto result = ASSERT_RESULT(conn_B.FetchAllAsString("SELECT * FROM my_table ORDER BY key"));
  ASSERT_EQ(result, initial_data);

  // Pause DDL processing then create another table.
  auto unreplicated_table_name = "unreplicated_table";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ASSERT_OK(conn_A.ExecuteFormat("CREATE TABLE $0 (key int primary key)", unreplicated_table_name));
  ASSERT_OK(conn_A.ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1, 200) as i", unreplicated_table_name));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
  ASSERT_NOK_STR_CONTAINS(
      conn_B.FetchAllAsString(Format("SELECT * FROM $0 ORDER BY key", unreplicated_table_name)),
      "does not exist");

  // Failover to B using xCluster failover API.
  auto namespace_id_B =
      ASSERT_RESULT(XClusterTestUtils::GetNamespaceId(*cluster_B_->client_, namespace_name));
  ASSERT_OK(XClusterFailover(kReplicationGroupId));
  ASSERT_OK(WaitForReadOnlyModeOnAllTServers(
      namespace_id_B, /*is_read_only=*/false, &consumer_cluster_));
  ASSERT_OK(VerifyUniverseReplicationDeleted(
      consumer_cluster_.mini_cluster_.get(), consumer_client(), kReplicationGroupId,
      kRpcTimeout * 1000));

  // Verify that first table still exists with all its data.
  result = ASSERT_RESULT(conn_B.FetchAllAsString("SELECT * FROM my_table ORDER BY key"));
  ASSERT_EQ(result, initial_data);
  // Re-verify that second table does not exist.
  ASSERT_NOK_STR_CONTAINS(
      conn_B.FetchAllAsString("SELECT * FROM my_table2 ORDER BY key"), "does not exist");

  // Try recreating a table with the same colocation_id as the second table.
  // The data that was replicated from A with this colocation_id should not be visible.
  auto unreplicated_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
      &producer_cluster_, namespace_name, /*schema_name=*/"", unreplicated_table_name))));
  auto colocation_id = unreplicated_table->schema().colocation_id();

  ASSERT_OK(conn_B.ExecuteFormat(
      "CREATE TABLE $0 (key int primary key) WITH (colocation_id = $1)", unreplicated_table_name,
      colocation_id));
  ASSERT_OK(conn_B.ExecuteFormat(
      "INSERT INTO $0 SELECT i FROM generate_series(1000, 1010) as i", unreplicated_table_name));

  // Verify that we don't have any extra rows from the first table.
  ASSERT_EQ(
      ASSERT_RESULT(conn_B.FetchRow<pgwrapper::PGUint64>(
          Format("SELECT SUM(key) FROM $0", unreplicated_table_name))),
      11055);

  // Run a compaction to ensure nothing extra is cleaned up.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 5;
  SleepFor(MonoDelta::FromSeconds(FLAGS_timestamp_history_retention_interval_sec + 5));
  ASSERT_OK(consumer_cluster()->CompactTablets());
  ASSERT_EQ(
      ASSERT_RESULT(conn_B.FetchRow<pgwrapper::PGUint64>(
          Format("SELECT SUM(key) FROM $0", unreplicated_table_name))),
      11055);
}

using XClusterDDLReplicationSetupTest = XClusterDDLReplicationSwitchoverTest;

TEST_F(XClusterDDLReplicationSetupTest, ReplicationSetUpBumpsOidCounter) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  // The resulting statement will consume 100 pg_enum OIDs.
  auto CreateGiantEnumStatement = [](std::string name) {
    std::string result = Format("CREATE TYPE $0 AS ENUM ('l0'", name);
    for (int i = 1; i < 100; i++) {
      result += Format(", 'l$0'", i);
    }
    return result + ");";
  };

  google::SetVLOGLevel("catalog_manager*", 1);
  google::SetVLOGLevel("pg_client_service*", 1);
  google::SetVLOGLevel("xcluster_source_manager", 1);
  // Cache only 30 OIDs at a time; see below for why this value was chosen.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_oid_cache_prefetch_size) = 30;

  auto param = XClusterDDLReplicationTestBase::kDefaultParams;
  param.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(param));

  // Create a giant enum on cluster A.
  {
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.Execute(CreateGiantEnumStatement("first_enum")));
    // Backup requires at least one table so create one.
    ASSERT_OK(conn.Execute("CREATE TABLE my_table (x INT);"));
  }

  // Simulate a legacy database that was backed up and restored before we added the code for
  // advancing OIDs counters on restore.  Here we reset OID counters on A by backing up then
  // restoring the database on cluster A without advancing the OID counters.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_oid_advance_on_restore) = true;
  ASSERT_OK(BackupFromProducer());
  SetReplicationDirection(ReplicationDirection::BToA);
  ASSERT_OK(RestoreToConsumer());
  SetReplicationDirection(ReplicationDirection::AToB);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_oid_advance_on_restore) = false;

  // Allocate a few OIDs on A to force caching of normal space OIDs.
  {
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.Execute("CREATE TABLE exercise_cache (x INT);"));
  }

  // Set up xCluster replication with a nonempty database.
  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());

  // At this point, in the absence of OID cache invalidation, we would still have OIDs cached on A
  // from before replication was set up.  (Replication setup does create some objects, consuming
  // OIDs, but not enough to exhaust the cache size of 30 we have set.)
  //
  // Importantly, we do not have enough OIDs cached to handle an entire giant enum.

  {
    // Drop via manual DDL replication the enum on only cluster A.
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.Execute(R"(
                     SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=1;
                     DROP TYPE first_enum;
                     SET yb_xcluster_ddl_replication.enable_manual_ddl_replication=0;)"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    // Now create a new giant enum via normal DDL replication.  If we did not bump up the normal
    // space OID counter and invalidate on A then this will cause a OID collision on cluster B
    // because the new enum on A will use OIDs freed up by dropping the previous enum but those OIDs
    // are still in use on B because the previous enum still exists there.
    ASSERT_OK(conn.Execute(CreateGiantEnumStatement("second_enum")));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }
}

TEST_F(XClusterDDLReplicationSetupTest, CheckpointingSetUpBumpsOidCounters) {
  ASSERT_OK(SetUpClusters());

  auto CreateTableWithOid = [&](std::string tablename, uint32_t oid) -> Status {
    auto conn = VERIFY_RESULT(cluster_A_->ConnectToDB(namespace_name));
    return conn.ExecuteFormat(
        "SET yb_binary_restore = true;"
        "SET yb_ignore_pg_class_oids = false;"
        "SET yb_ignore_relfilenode_ids = false;"
        "SELECT pg_catalog.binary_upgrade_set_next_heap_pg_class_oid('$0'::pg_catalog.oid);"
        "SELECT pg_catalog.binary_upgrade_set_next_heap_relfilenode('$0'::pg_catalog.oid);"
        "SELECT pg_catalog.binary_upgrade_set_next_pg_type_oid('$1'::pg_catalog.oid);"
        "SELECT pg_catalog.binary_upgrade_set_next_array_pg_type_oid('$2'::pg_catalog.oid);"
        "CREATE TABLE $3 (x INT);",
        oid, oid + 1, oid + 2, tablename);
  };

  auto GetTableOid = [&](std::string tablename) -> Result<uint32_t> {
    auto conn = VERIFY_RESULT(cluster_A_->ConnectToDB(namespace_name));
    return conn.FetchRow<pgwrapper::PGOid>(
        Format("SELECT oid FROM pg_class WHERE relname = '$0'", tablename));
  };

  google::SetVLOGLevel("catalog_manager*", 1);

  // Create a hidden normal table above where the normal OID counter points.
  ASSERT_OK(EnablePITROnClusters());
  const uint32_t normal_table_oid = 50'000;
  ASSERT_OK(CreateTableWithOid("normal_table", normal_table_oid));
  {
    auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
    ASSERT_OK(conn.Execute("DROP TABLE normal_table;"));
  }
  // Create a non-hidden secondary space table above where the secondary OID counter points.
  const uint32_t secondary_table_oid = kPgFirstSecondarySpaceObjectId + 70'000;
  ASSERT_OK(CreateTableWithOid("secondary_table", secondary_table_oid));

  // Checkpoint the namespace for xCluster automatic replication; this should advance both OID
  // counters as needed.
  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));

  // Verify the normal space OID counter has advanced by creating a probe table.
  auto conn = ASSERT_RESULT(cluster_A_->ConnectToDB(namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE probe_table (y INT);"));
  auto probe_oid = ASSERT_RESULT(GetTableOid("probe_table"));
  ASSERT_GE(probe_oid, normal_table_oid);
  ASSERT_LT(probe_oid, kPgUpperBoundNormalObjectId);

  // Verify the secondary space OID counter has advanced by directly reserving the next (uncached)
  // secondary space OID.
  {
    master::GetNamespaceInfoResponsePB resp;
    ASSERT_OK(producer_client()->GetNamespaceInfo(namespace_name, YQL_DATABASE_PGSQL, &resp));
    NamespaceId namespace_id = resp.namespace_().id();
    uint32_t begin_oid, end_oid;
    ASSERT_OK(producer_client()->ReservePgsqlOids(
        namespace_id, /*next_oid=*/0, /*count=*/1, /*use_secondary_space=*/true, &begin_oid,
        &end_oid));
        ASSERT_GE(begin_oid, secondary_table_oid);
  }
}

class XClusterDDLReplicationAddDropColumnTest : public XClusterDDLReplicationTest {
 public:
  void SetUp() override {
    YB_SKIP_TEST_IN_TSAN();
    TEST_SETUP_SUPER(XClusterDDLReplicationTest);

    ASSERT_OK(SetUpClustersAndReplication());

    auto consumer_namespace_id = ASSERT_RESULT(GetNamespaceId(consumer_client()));
    consumer_database_oid_ = ASSERT_RESULT(GetPgsqlDatabaseOid(consumer_namespace_id));
  }

  Status PerformStep(size_t step) {
    // Step 0 is initial table creation.
    if (step == 0) {
      RETURN_NOT_OK(producer_conn_->ExecuteFormat(
          "CREATE TABLE IF NOT EXISTS $0($1 int)", kTableName, kColumnNames[0]));
      return producer_conn_->ExecuteFormat(
          "INSERT INTO $0($1) values ($2)", kTableName, kColumnNames[0], 0);
    }
    // Odd steps are add column, even steps are drop column.
    if (step % 2) {
      LOG(INFO) << "STARTING STEP " << step << ": ADD COLUMN " << kColumnNames[step / 2 + 1];
      RETURN_NOT_OK(producer_conn_->ExecuteFormat(
          "ALTER TABLE $0 ADD COLUMN $1 int", kTableName, kColumnNames[step / 2 + 1]));
      RETURN_NOT_OK(producer_conn_->ExecuteFormat(
          "INSERT INTO $0($1,$2) values ($3,$3)", kTableName, kColumnNames[0],
          kColumnNames[step / 2 + 1], step));
    } else {
      LOG(INFO) << "STARTING STEP " << step << ": DROP COLUMN " << kColumnNames[step / 2];
      RETURN_NOT_OK(producer_conn_->ExecuteFormat(
          "ALTER TABLE $0 DROP COLUMN $1", kTableName, kColumnNames[step / 2]));
      RETURN_NOT_OK(producer_conn_->ExecuteFormat(
          "INSERT INTO $0($1) values ($2)", kTableName, kColumnNames[0], step));
    }
    return Status::OK();
  }

  Result<uint64_t> GetConsumerCatalogVersion() {
    return consumer_conn_->FetchRow<pgwrapper::PGUint64>(Format(
        "SELECT current_version FROM pg_yb_catalog_version WHERE db_oid = $0",
        consumer_database_oid_));
  }

  Status WaitForCatalogVersionToPropagate() {
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          auto current_version = VERIFY_RESULT(GetConsumerCatalogVersion());
          if (current_version < last_consumer_catalog_version_) {
            return false;
          }
          last_consumer_catalog_version_ = current_version;
          return true;
        },
        kRpcTimeout * 1s, "Wait for new catalog version to propagate"));
    return Status::OK();
  }

  Status VerifyTargetData(bool is_paused) {
    RETURN_NOT_OK(WaitForCatalogVersionToPropagate());
    if (!is_paused) {
      // Tables should have the same schema and data.
      for (const auto& query :
           {Format(kDataQueryStr, kTableName, kColumnNames[0]),
            Format(kSchemaQueryStr, kTableName)}) {
        auto producer_output = VERIFY_RESULT(producer_conn_->FetchAllAsString(query));
        auto consumer_output = VERIFY_RESULT(consumer_conn_->FetchAllAsString(query));
        SCHECK_EQ(producer_output, consumer_output, IllegalState, "Data mismatch");
      }
      return Status::OK();
    }

    // Capture the expected output at the pause step.
    if (paused_expected_data_output_.empty()) {
      paused_expected_data_output_ = VERIFY_RESULT(
          producer_conn_->FetchAllAsString(Format(kDataQueryStr, kTableName, kColumnNames[0])));
      paused_expected_schema_output_ =
          VERIFY_RESULT(producer_conn_->FetchAllAsString(Format(kSchemaQueryStr, kTableName)));
      LOG(INFO) << "Paused expected data output: " << paused_expected_data_output_;
      LOG(INFO) << "Paused expected schema output: " << paused_expected_schema_output_;
    }

    // Consumer should be stuck on paused step.
    auto consumer_output = VERIFY_RESULT(
        consumer_conn_->FetchAllAsString(Format(kDataQueryStr, kTableName, kColumnNames[0])));
    SCHECK_EQ(paused_expected_data_output_, consumer_output, IllegalState, "Data mismatch");
    auto consumer_schema_output =
        VERIFY_RESULT(consumer_conn_->FetchAllAsString(Format(kSchemaQueryStr, kTableName)));
    SCHECK_EQ(
        paused_expected_schema_output_, consumer_schema_output, IllegalState, "Schema mismatch");

    return Status::OK();
  }

  Status WaitForDDLReplication(bool is_paused) {
    if (!is_paused) {
      return WaitForSafeTimeToAdvanceToNow();
    }
    // Other pollers asides from ddl_queue should still be able to advance.
    return WaitForSafeTimeToAdvanceToNowWithoutDDLQueue();
  }

  Status RunTest(size_t step_to_pause_on) {
    bool is_paused = false;
    last_consumer_catalog_version_ = VERIFY_RESULT(GetConsumerCatalogVersion());

    for (size_t step = 0; step <= kNumSteps; ++step) {
      RETURN_NOT_OK(PerformStep(step));
      RETURN_NOT_OK(WaitForDDLReplication(is_paused));

      if (step == step_to_pause_on) {
        is_paused = true;
        LOG(INFO) << "STARTING STEP " << step_to_pause_on << ": PAUSING";
        ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = is_paused;
      }

      RETURN_NOT_OK(VerifyTargetData(is_paused));
    }

    // Unpause and verify that the consumer catches up.
    LOG(INFO) << "STARTING STEP " << kNumSteps + 1 << ": UNPAUSE";
    is_paused = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = is_paused;
    RETURN_NOT_OK(WaitForDDLReplication(is_paused));
    RETURN_NOT_OK(VerifyTargetData(is_paused));

    // Reset state.
    LOG(INFO) << "STARTING STEP " << kNumSteps + 2 << ": RESET";
    RETURN_NOT_OK(producer_conn_->ExecuteFormat("DELETE FROM $0", kTableName));
    RETURN_NOT_OK(WaitForDDLReplication(is_paused));
    RETURN_NOT_OK(VerifyTargetData(is_paused));
    paused_expected_data_output_.clear();
    paused_expected_schema_output_.clear();

    return Status::OK();
  }

 protected:
  const std::vector<std::string> kColumnNames = {"a", "b", "c"};
  const size_t kNumSteps = (kColumnNames.size() - 1) * 2;
  const std::string kTableName = "add_drop_column_table";
  const std::string kDataQueryStr = "SELECT * FROM $0 ORDER BY $1";
  const std::string kSchemaQueryStr =
      "SELECT column_name, data_type FROM information_schema.columns WHERE table_name = '$0' ORDER "
      "BY column_name";

  std::string paused_expected_data_output_;
  std::string paused_expected_schema_output_;

  uint32_t consumer_database_oid_;
  uint64_t last_consumer_catalog_version_ = 0;
};

TEST_F(XClusterDDLReplicationAddDropColumnTest, AddDropColumns) {
  // Repeatedly add/drop columns while inserting data. Run the test multiple times with a pause
  // after each add/drop. Ensure that the consumer is able to still read older data if paused even
  // as other streams are making progress.
  for (size_t i = 0; i < kNumSteps; ++i) {
    LOG(INFO) << "Running test with pause on step " << i;
    ASSERT_OK(RunTest(i));
    LOG(INFO) << "Finished running test with pause on step " << i;
  }
}

TEST_F(XClusterDDLReplicationTest, PackedSchemaLag) {
  // Test the case that one tablet is lagging while other tablets for the same table are processing
  // multiple CMOPs. When the lagging tablet catches up, it should still be able to process the
  // older packing schema versions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  // Lower the checkpoint interval on the source.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 1000;
  // Only store 3 old schema versions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_max_old_schema_versions) = 3;

  ASSERT_OK(SetUpClustersAndCheckpointReplicationGroup());
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(key int primary key) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 ADD COLUMN a int"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i FROM generate_series(1, 100) as i"));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Ensure that we create a checkpoint on the source.
  SleepFor(MonoDelta::FromMilliseconds(FLAGS_cdc_state_checkpoint_update_interval_ms * 5));

  // Pick a tablet to lag.
  auto producer_table =
      ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "tbl1"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(producer_client()->GetTabletsFromTableId(producer_table.table_id(), 0, &tablets));
  ASSERT_EQ(tablets.size(), 3);
  auto tablet_id_to_lag = tablets[0].tablet_id();

  // Bump up the checkpoint interval to prevent any further checkpoints.
  // On restart GetChanges for the lagging tablet will restart from the checkpoint we created above.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 1000 * 60 * 60;

  // Block xCluster replication for the lagging tablet.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = tablet_id_to_lag;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;

  // Write some more rows with the current schema.
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i FROM generate_series(101, 200) as i"));

  // Now perform 2 schema changes.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 ADD COLUMN b int"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i,i FROM generate_series(201, 300) as i"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 ADD COLUMN c int"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO tbl1 SELECT i,i,i,i FROM generate_series(301, 400) as i"));

  // Safe time should be stuck due to the lagging tablet.
  ASSERT_OK(VerifySafeTimeDoesNotAdvanceToNow());

  // Force the source to use the earlier checkpoint instead of using its in-memory checkpoints.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_force_get_checkpoint_from_cdc_state) = true;
  // Restart TServers to wipe cached schema versions on the target.
  ASSERT_OK(consumer_cluster_.mini_cluster_->RestartSync());

  // Unblock xCluster replication.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  // Verify the schema versions stored in the stream entry on the target.
  auto stream_id = ASSERT_RESULT(GetCDCStreamID(producer_table.table_id()));

  auto get_stream_entry = [&]() -> Result<cdc::StreamEntryPB> {
    auto producer_map =
        VERIFY_RESULT(GetClusterConfig(consumer_cluster_)).consumer_registry().producer_map();
    auto stream_map = producer_map.at(kReplicationGroupId.ToString()).stream_map();
    return stream_map.at(stream_id.ToString());
  };
  auto initial_stream_entry = ASSERT_RESULT(get_stream_entry());
  LOG(INFO) << "Initial stream entry: " << initial_stream_entry.DebugString();
  ASSERT_EQ(initial_stream_entry.schema_versions().old_producer_schema_versions_size(), 3);
  ASSERT_EQ(initial_stream_entry.schema_versions().old_consumer_schema_versions_size(), 3);

  // Run a DROP COLUMN, this will create 2 new schemas, so it should kick out the 2 oldest schema
  // versions in the map.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 DROP COLUMN a"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i,i FROM generate_series(401, 500) as i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  auto final_stream_entry = ASSERT_RESULT(get_stream_entry());
  LOG(INFO) << "Final stream entry: " << final_stream_entry.DebugString();
  ASSERT_EQ(final_stream_entry.schema_versions().old_producer_schema_versions_size(), 3);
  ASSERT_EQ(final_stream_entry.schema_versions().old_consumer_schema_versions_size(), 3);
  // Verify that the 2 oldest schema versions are not present in the map.
  ASSERT_EQ(
      std::ranges::find(
          final_stream_entry.schema_versions().old_producer_schema_versions(),
          initial_stream_entry.schema_versions().old_producer_schema_versions(0)),
      final_stream_entry.schema_versions().old_producer_schema_versions().end());
  ASSERT_EQ(
      std::ranges::find(
          final_stream_entry.schema_versions().old_producer_schema_versions(),
          initial_stream_entry.schema_versions().old_producer_schema_versions(1)),
      final_stream_entry.schema_versions().old_producer_schema_versions().end());
}

// Regression test for #31533. Old SchemaVersionsPB records where old_consumer_schema_version was 0
// (proto3 default so not serialized) and post-upgrade the lockstep iteration over
// old_producer/consumer arrays read past the empty consumer side. The fix repairs the in-memory
// cluster_config during XClusterTargetManager::SysCatalogLoaded; the next CMOP persists it.
TEST_F(XClusterDDLReplicationTest, RepairOldSchemaVersionsOnLoad) {
  ASSERT_OK(SetUpClustersAndCheckpointReplicationGroup());
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(key int primary key)"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 ADD COLUMN a int"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i FROM generate_series(1, 10) as i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_table =
      ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "tbl1"));
  auto stream_id = ASSERT_RESULT(GetCDCStreamID(producer_table.table_id()));

  auto get_schema_versions = [&]() -> Result<cdc::SchemaVersionsPB> {
    auto producer_map =
        VERIFY_RESULT(GetClusterConfig(consumer_cluster_)).consumer_registry().producer_map();
    auto stream_map = producer_map.at(kReplicationGroupId.ToString()).stream_map();
    return stream_map.at(stream_id.ToString()).schema_versions();
  };

  // Initial state: the ALTER produced one old schema-version pair.
  auto initial = ASSERT_RESULT(get_schema_versions());
  ASSERT_GT(initial.old_producer_schema_versions_size(), 0);
  ASSERT_EQ(
      initial.old_producer_schema_versions_size(), initial.old_consumer_schema_versions_size());

  // Pause replication while we modify the syscatalog.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/false));

  // Clear old_consumer_schema_versions and persist. This simulates the upgrade behaviour that
  // results in old_producer_schema_versions_size != old_consumer_schema_versions_size.
  {
    auto* leader_master = ASSERT_RESULT(consumer_cluster()->GetLeaderMiniMaster());
    auto& catalog_mgr = leader_master->catalog_manager_impl();
    const auto epoch = catalog_mgr.GetLeaderEpochInternal();
    auto cluster_config = catalog_mgr.ClusterConfig();
    auto l = cluster_config->LockForWrite();
    auto& stream_entry = (*(*l.mutable_data()
                                 ->pb.mutable_consumer_registry()
                                 ->mutable_producer_map())[kReplicationGroupId.ToString()]
                               .mutable_stream_map())[stream_id.ToString()];
    stream_entry.mutable_schema_versions()->clear_old_consumer_schema_versions();
    ASSERT_EQ(stream_entry.schema_versions().old_producer_schema_versions_size(), 1);
    ASSERT_EQ(stream_entry.schema_versions().old_consumer_schema_versions_size(), 0);
    ASSERT_OK(catalog_mgr.sys_catalog()->Upsert(epoch, cluster_config.get()));
    l.Commit();
  }

  // Restart the consumer master; SysCatalogLoaded should repair in-memory.
  ASSERT_OK(ASSERT_RESULT(consumer_cluster()->GetLeaderMiniMaster())->Restart());
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));

  auto repaired = ASSERT_RESULT(get_schema_versions());
  ASSERT_EQ(
      repaired.old_producer_schema_versions_size(), repaired.old_consumer_schema_versions_size());
  ASSERT_GT(repaired.old_producer_schema_versions_size(), 0);

  // Trigger another DDL; the natural CMOP path will Upsert the repaired cluster_config to
  // syscatalog. After this, sizes still match and we keep making progress on replication.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE tbl1 ADD COLUMN b int"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT i,i,i FROM generate_series(11, 20) as i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  auto final = ASSERT_RESULT(get_schema_versions());
  ASSERT_EQ(final.old_producer_schema_versions_size(), final.old_consumer_schema_versions_size());
  ASSERT_GT(final.old_producer_schema_versions_size(), 0);
}

TEST_F(XClusterDDLReplicationTest, DocdbNextColumnAboveLastUsedColumn) {
  // This test checks the hard case of whether or not backup and
  // restore preserves the next DocDB column ID correctly: when the
  // next DocDB column ID is higher than the last undeleted Postgres
  // column ID.

  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }
  auto param = XClusterDDLReplicationTestBase::kDefaultParams;
  param.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(param));

  {
    ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT);"));
    ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));
    ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN z INT;"));
    ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table DROP COLUMN z;"));
  }

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());

  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN q INT;"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x, y, q) VALUES (1,2,3), (4,5,6);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto GetRows = [&](Cluster& cluster) -> Result<std::string> {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    return conn.FetchAllAsString("SELECT * FROM my_table ORDER BY x", ", ", "\n");
  };

  auto producer_rows = ASSERT_RESULT(GetRows(producer_cluster_));
  auto consumer_rows = ASSERT_RESULT(GetRows(consumer_cluster_));
  ASSERT_EQ(producer_rows, consumer_rows);
}

TEST_F(XClusterDDLReplicationTest, FailedSchemaChangeOnSource) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT);"));

  // Do a few failing ADD COLUMN DDLs, which might bump the next DocDB column ID.
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1;"));
  ASSERT_NOK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y TEXT;"));
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1;"));
  ASSERT_NOK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y TEXT;"));

  // In the absence of rollback of the next DocDB column ID counter,
  // this column will have different DocDB column IDs on source and
  // target.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN z INT;"));

  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x, z) VALUES (1,2), (3,4);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto GetRows = [&](Cluster& cluster) -> Result<std::string> {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    return conn.FetchAllAsString("SELECT * FROM my_table ORDER BY x", ", ", "\n");
  };

  auto producer_rows = ASSERT_RESULT(GetRows(producer_cluster_));
  auto consumer_rows = ASSERT_RESULT(GetRows(consumer_cluster_));
  ASSERT_EQ(producer_rows, consumer_rows);
}

TEST_F(XClusterDDLReplicationTest, FailedSchemaChangeOnSourceWithPartitioning) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT) PARTITION BY RANGE (x);"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE my_table_1 PARTITION OF my_table FOR VALUES FROM (1) TO (100000);"));

  // Do a few failing ADD COLUMN DDLs, which might bump the next DocDB column ID.
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1;"));
  ASSERT_NOK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1;"));
  ASSERT_NOK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));

  // In the absence of rollback of the next DocDB column ID counter,
  // this column will have different DocDB column IDs on source and
  // target.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN z INT;"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_docdb_log_write_batches) = true;
  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x, z) VALUES (1,2), (33333,44444);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto GetRows = [&](Cluster& cluster) -> Result<std::string> {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    return conn.FetchAllAsString("SELECT * FROM my_table ORDER BY x", ", ", "\n");
  };

  auto producer_rows = ASSERT_RESULT(GetRows(producer_cluster_));
  auto consumer_rows = ASSERT_RESULT(GetRows(consumer_cluster_));
  ASSERT_EQ(producer_rows, consumer_rows);
}

TEST_F(XClusterDDLReplicationTest, FailedSchemaChangeOnTarget) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Fail the ADD COLUMN DDL at least once on the target before letting it succeed:
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1'000'000;
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN z INT;"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x, y, z) VALUES (1,2,3), (4,5,6);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto GetRows = [&](Cluster& cluster) -> Result<std::string> {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    return conn.FetchAllAsString("SELECT * FROM my_table ORDER BY x", ", ", "\n");
  };

  auto producer_rows = ASSERT_RESULT(GetRows(producer_cluster_));
  auto consumer_rows = ASSERT_RESULT(GetRows(consumer_cluster_));
  ASSERT_EQ(producer_rows, consumer_rows);
}

TEST_F(XClusterDDLReplicationTest, ColumnIdsOnFailover) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(EnablePITROnClusters());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto hybrid_time =
      consumer_cluster_.mini_cluster_->mini_tablet_server(0)->server()->Clock()->Now();

  // Fail the DDL apply, but let replication to the tablet keep running.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_docdb_log_write_batches) = true;

  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE my_table ADD COLUMN q TEXT DEFAULT 'default_foobar';"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x) VALUES (777777);"));

  // Wait for writes to propagate but do not wait for the DDL to be successfully replicated.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Perform failover:
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));
  ASSERT_OK(PerformPITROnConsumerCluster(hybrid_time));
  ASSERT_OK(DeleteUniverseReplication(
      kReplicationGroupId, consumer_client(), consumer_cluster_.mini_cluster_.get()));
  // Wait for role change/readability to propagate to consumer TServer.
  auto* consumer_tablet_server = consumer_cluster_.mini_cluster_->mini_tablet_server(0)->server();
  auto namespace_id = ASSERT_RESULT(GetNamespaceId(consumer_client()));
  auto& consumer_xcluster_context = consumer_tablet_server->GetXClusterContext();
  ASSERT_OK(WaitFor(
      [&]() -> bool {
        return !consumer_xcluster_context.IsTargetAndInAutomaticMode(namespace_id) &&
               !consumer_xcluster_context.IsReadOnlyMode(namespace_id);
      },
      10s, "Wait for TServer to know that it is no longer a target"));

  ASSERT_OK(consumer_conn_->Execute("ALTER TABLE my_table ADD COLUMN q INT;"));

  auto result =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM my_table", ", ", "\n"));
  ASSERT_EQ(result, "");

  ASSERT_OK(consumer_conn_->Execute("INSERT INTO my_table (x,q) VALUES (777777, 666666);"));
  result = ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM my_table", ", ", "\n"));
  ASSERT_EQ(result, "777777, 666666");
}

TEST_F(XClusterDDLReplicationTest, RollbackPreservesDeletedColumns) {
  // Set up xCluster automatic mode replication so we will be rolling back next DocDB column IDs
  // counter as part of failed DDLs.
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE my_table (x INT);"));
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1;"));
  ASSERT_NOK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE my_table ADD COLUMN y INT;"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_docdb_log_write_batches) = true;
  ASSERT_OK(producer_conn_->Execute("INSERT INTO my_table (x, y) VALUES (1,2), (33333,44444);"));
  ASSERT_OK(producer_conn_->Execute("UPDATE my_table SET y = 55555 WHERE x = 1;"));

  // Ensure the writes and column changes are outside the history retention interval we are going to
  // compact with.
  std::this_thread::sleep_for(20s);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 10;
  ASSERT_OK(producer_cluster()->FlushTablets());
  ASSERT_OK(producer_cluster()->CompactTablets());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 30000;

  auto result =
      ASSERT_RESULT(producer_conn_->FetchAllAsString(
          "SELECT * FROM my_table ORDER BY x", ", ", "\n"));
  ASSERT_EQ(result, "1, 55555\n33333, 44444");
}

// Make sure we can create Colocated db and table on both clusters that is not affected by an the
// replication of a different database.
TEST_F(XClusterDDLReplicationTest, CreateNonXClusterColocatedDb) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kColocatedDB = "colocated_db";
  const auto kCreateTableStmt = "CREATE TABLE tbl1(a int)";
  const auto kInsertStmt = "INSERT INTO tbl1 VALUES (1)";

  ASSERT_OK(CreateDatabase(&consumer_cluster_, kColocatedDB, /*colocated=*/true));
  auto c_conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(kColocatedDB));
  ASSERT_OK(c_conn.Execute(kCreateTableStmt));
  ASSERT_OK(c_conn.Execute(kInsertStmt));

  ASSERT_OK(CreateDatabase(&producer_cluster_, kColocatedDB, /*colocated=*/true));
  auto p_conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(kColocatedDB));
  ASSERT_OK(p_conn.Execute(kCreateTableStmt));
  ASSERT_OK(p_conn.Execute(kInsertStmt));
}

class XClusterDDLReplicationTableRewriteTest : public XClusterDDLReplicationTest {
 public:
  void SetUp() override {
    YB_SKIP_TEST_IN_TSAN();
    TEST_SETUP_SUPER(XClusterDDLReplicationTest);

    ASSERT_OK(SetUpClustersAndReplication());

    // Create a base table and insert some rows.
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0($1 int, $2 int)", kBaseTableName_, kKeyColumnName, kColumn2Name_));
    producer_base_table_name_ = ASSERT_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name*/ "", kBaseTableName_));

    // Create index on the second column.
    ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX $0 ON $1($2 ASC)",
        kIndexTableName_, kBaseTableName_, kColumn2Name_));

    // Check number of tables in the universe replication.
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    master::GetUniverseReplicationResponsePB resp;
    ASSERT_OK(VerifyUniverseReplication(&resp));
    EXPECT_EQ(resp.entry().tables_size(), 4);  // ddl_queue + base_table + index + sequences_data

    // Check the second column is indexed.
    VerifyIndex(kColumn2Name_, /* expected_indexed */ true);
  }

  void VerifyIndex(const std::string& column_name, bool expected_indexed) {
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    const auto stmt =
        Format("SELECT COUNT(*) FROM $0 WHERE $1 = 1", kBaseTableName_, column_name);
    ASSERT_EQ(expected_indexed, ASSERT_RESULT(producer_conn_->HasIndexScan(stmt)));
    ASSERT_EQ(expected_indexed, ASSERT_RESULT(consumer_conn_->HasIndexScan(stmt)));
  }

  void VerifyTableRewrite() {
    // Verify table rewrite change the table id.
    auto producer_base_table_name_after_rewrite = ASSERT_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, "", kBaseTableName_));
    ASSERT_NE(producer_base_table_name_.table_id(),
        producer_base_table_name_after_rewrite.table_id());
    // Verify data has been replicated.
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(VerifyWrittenRecords({kBaseTableName_}));
  }

  const std::string kBaseTableName_ = "base_table";
  const std::string kIndexTableName_ = "idx";
  const std::string kColumn2Name_ = "b";
  client::YBTableName producer_base_table_name_;
};

TEST_F(XClusterDDLReplicationTableRewriteTest, AddAndDropPrimaryKeyTest) {
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName_));

  // Execute ADD PRIMARY KEY table rewrite.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD PRIMARY KEY ($1 ASC);",
      kBaseTableName_, kKeyColumnName));
  VerifyIndex(kKeyColumnName, /* expected_indexed */ true);
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(101, 200) as i;",
      kBaseTableName_));
  VerifyTableRewrite();

  // Execute DROP PRIMARY KEY table rewrite.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 DROP CONSTRAINT $1;",
      kBaseTableName_, kBaseTableName_ + "_pkey"));
  VerifyIndex(kKeyColumnName, /* expected_indexed */ false);
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;",
      kBaseTableName_));
  VerifyTableRewrite();

  // Verify column 2 is still indexed after reindex from table rewrite.
  VerifyIndex(kColumn2Name_, /* expected_indexed */ true);
}

TEST_F(XClusterDDLReplicationTableRewriteTest, AddColumnPrimaryKeyTest) {
  const std::string kColumn3Name = "c";

  // Execute ADD COLUMN .. PRIMARY KEY table rewrite.
  ASSERT_OK(producer_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN $1 int PRIMARY KEY;",
      kBaseTableName_, kColumn3Name));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2, i FROM generate_series(1, 100) as i;", kBaseTableName_));

  VerifyTableRewrite();

  // Verify new column is indexed.
  VerifyIndex(kColumn3Name, /* expected_indexed */ true);
  // Verify the second column is still indexed after reindex from table rewrite.
  VerifyIndex(kColumn2Name_, /* expected_indexed */ true);
}

TEST_F(XClusterDDLReplicationTableRewriteTest, AddColumnDefaultVolatile) {
  const std::string kColumn3Name = "created_at";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName_));

  // Execute ADD COLUMN ... DEFAULT (volatile) table rewrite.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ADD COLUMN $1 TIMESTAMP DEFAULT clock_timestamp() NOT NULL;",
      kBaseTableName_, kColumn3Name));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(101, 200) as i;",
      kBaseTableName_));

  // Make sure there isn't any NULL in the new column.
  auto producer_base_table_name_after_rewrite = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, "", kBaseTableName_));
  auto producer_scan_results =
      ASSERT_RESULT(ScanToStrings(producer_base_table_name_after_rewrite, &producer_cluster_));
  for (int row = 0; row < PQntuples(producer_scan_results.get()); ++row) {
    auto prod_val = EXPECT_RESULT(pgwrapper::ToString(producer_scan_results.get(), row, 2));
    ASSERT_NE(prod_val, "NULL");
  }

  VerifyTableRewrite();

  // Verify column 2 is still indexed after reindex from table rewrite.
  VerifyIndex(kColumn2Name_, /* expected_indexed */ true);
}

TEST_F(XClusterDDLReplicationTableRewriteTest, AddColumnGeneratedAlwaysAsIdentity) {
  const std::string kColumn3Name = "new_id";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName_));

  // Ensure that this does not call any sequence functions (e.g. nextval) on the target.
  // If those were to be called, then the DDL would fail with "Sequence manipulation
  // functions are forbidden".
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ADD COLUMN $1 INT GENERATED ALWAYS AS IDENTITY;", kBaseTableName_,
      kColumn3Name));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(101, 200) as i;", kBaseTableName_));

  VerifyTableRewrite();
}

TEST_F(XClusterDDLReplicationTableRewriteTest, AlterColumnType) {
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName_));

  // Test 1: ALTER TYPE on indexed column (triggers index recreation + reindex)
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE float USING(random());",
      kBaseTableName_, kColumn2Name_));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(101, 200) as i;",
      kBaseTableName_));
  VerifyTableRewrite();
  VerifyIndex(kColumn2Name_, /* expected_indexed */ true);

  // Test 2: ALTER TYPE on non-indexed column (reindex only)
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE float USING(random());",
      kBaseTableName_, kKeyColumnName));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(201, 300) as i;",
      kBaseTableName_));
  VerifyTableRewrite();
  VerifyIndex(kColumn2Name_, /* expected_indexed */ true);
}

TEST_F(XClusterDDLReplicationTableRewriteTest, IncrementalSafeTimeBump) {
  // Test that the incremental safe time bump works correctly for a table rewrite.
  const std::string kColumn3Name = "created_at";
  const auto consumer_original_oid = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", kBaseTableName_)));

  // Block full completion of the ddl queue handler.
  // This will cause us to not bump the safe time to the apply safe time, meaning that the only
  // safe time bump will be by the incremental safe time bump.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = true;

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(1, 100) as i;", kBaseTableName_));
  // Execute ADD COLUMN ... DEFAULT (volatile) table rewrite.
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ADD COLUMN $1 TIMESTAMP DEFAULT clock_timestamp() NOT NULL;", kBaseTableName_,
      kColumn3Name));

  // Wait for table rewrite on the target.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        // Wait until PG reports the table rewrite is done (using the new oid).
        auto table_oid = VERIFY_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
            Format("SELECT relfilenode FROM pg_class WHERE relname = '$0'", kBaseTableName_)));
        return table_oid != consumer_original_oid;
      },
      kRpcTimeout * 1s, "Wait for table rewrite to complete"));

  // TODO(#27071) Remove this waitfor once we have better fencing.
  ASSERT_NOK(WaitForSafeTimeToAdvanceToNow());

  // Compare the data on both clusters.
  // Data should match since we should have bumped up the safe time incrementally to the alter
  // table's commit time.
  ASSERT_OK(VerifyWrittenRecords({kBaseTableName_}));

  // Add more data and verify that it is replicated.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end) = false;
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i%2 FROM generate_series(101, 200) as i;", kBaseTableName_));
  VerifyTableRewrite();
}

TEST_F(XClusterDDLReplicationTableRewriteTest, AlterColumnTypeWithPrimaryKeyAndUniqueTest) {
  const std::string kTableName = "test_table";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ("
      "  key INT,"
      "  b VARCHAR(50),"
      "  c INT,"
      "  PRIMARY KEY (key, b),"
      "  UNIQUE (c, key, b)"
      ");", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (1, 'x', 100);", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Execute ALTER COLUMN TYPE on a primary key column
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN b TYPE TEXT;", kTableName));

  // Verify table rewrite
  auto producer_base_table_name_after_rewrite = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, "", kTableName));
  ASSERT_NE(producer_base_table_name_.table_id(),
      producer_base_table_name_after_rewrite.table_id());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords({kTableName}));
}

TEST_F(XClusterDDLReplicationTest, AlterColumnTypePartitioned) {
  ASSERT_OK(SetUpClustersAndReplication());
  const auto kPartitionedTableName = "partitioned_table";
  const auto kPartition1Name = "partitioned_table_p1";
  const auto kPartition2Name = "partitioned_table_p2";
  const auto kDataColumn = "data_col";

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 int, $2 int) PARTITION BY RANGE ($1)",
      kPartitionedTableName, kKeyColumnName, kDataColumn));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES FROM (0) TO (15)",
      kPartition1Name, kPartitionedTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 PARTITION OF $1 FOR VALUES FROM (15) TO (40)",
      kPartition2Name, kPartitionedTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 ($1, $2) SELECT i, random() FROM generate_series(1, 10) as i",
      kPartitionedTableName, kKeyColumnName, kDataColumn));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX partition_idx ON $0 ($1)", kPartitionedTableName, kDataColumn));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // ALTER TYPE on indexed column (triggers table rewrite + index recreation)
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE float USING(random())",
      kPartitionedTableName, kDataColumn));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 ($1, $2) SELECT i, random() FROM generate_series(11, 20) as i",
      kPartitionedTableName, kKeyColumnName, kDataColumn));

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify replication for parent table and all partitions
  for (const auto& table_name : {kPartitionedTableName, kPartition1Name, kPartition2Name}) {
    auto producer_table = ASSERT_RESULT(GetProducerTable(
        ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, "", table_name))));
    auto consumer_table = ASSERT_RESULT(GetConsumerTable(
        ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, "", table_name))));
    ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));
  }

  // ALTER TYPE on partition key should fail as it would require repartitioning existing data
  auto status = producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE bigint",
      kPartitionedTableName, kKeyColumnName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "partition key");
}

// Varchar to text doesn't rewrite the table but still rebuilds indexes.
TEST_F(XClusterDDLReplicationTest, AlterColumnTypeVarcharToText) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kTableName = "test_table";
  const auto kIndexName = "test_index";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 ($1 varchar)",
      kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 ($1) SELECT 'row_' || i FROM generate_series(1, 100) as i",
      kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1 (lower($2))", kIndexName, kTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_index_oid_before = ASSERT_RESULT(producer_conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", kIndexName)));
  auto consumer_index_oid_before = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", kIndexName)));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE text", kTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  CheckIndexRebuild(kTableName, kIndexName,
                    producer_index_oid_before, consumer_index_oid_before);
}

// Changing collation also skips table rewrite but needs index rebuild.
TEST_F(XClusterDDLReplicationTest, AlterColumnCollation) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kTableName = "test_table";
  const auto kIndexName = "test_index";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 text COLLATE \"C\")", kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 ($1) SELECT 'row_' || i FROM generate_series(1, 50) as i",
      kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (lower($2))",
      kIndexName, kTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_index_oid_before = ASSERT_RESULT(producer_conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", kIndexName)));
  auto consumer_index_oid_before = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", kIndexName)));

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "ALTER TABLE $0 ALTER COLUMN $1 TYPE text COLLATE \"en_US\"",
      kTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  CheckIndexRebuild(kTableName, kIndexName,
                    producer_index_oid_before, consumer_index_oid_before);
}

// A typmod-only ALTER COLUMN TYPE reuses expression and partial indexes unless
// yb_alter_type_reuse_expr_and_partial_indexes is off. The target must make the
// same reuse/rebuild decision as the source session did.
TEST_F(XClusterDDLReplicationTest, AlterColumnTypmodReuseExprAndPartialIndexes) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kTableName = "test_table";
  // The table comes first, followed by its indexes.
  const std::vector<std::string> kRelNames = {kTableName, "test_expr_index", "test_partial_index"};
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 ($1 varchar(10))", kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 ($1) SELECT 'row_' || i FROM generate_series(1, 50) as i",
      kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1 (lower($2))", kRelNames[1], kTableName, kKeyColumnName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1 ($2) WHERE $2 IS NOT NULL",
      kRelNames[2], kTableName, kKeyColumnName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // A table rewrite keeps the table's OID and changes only its relfilenode, so compare both.
  auto get_rel_ids =
      [&](pgwrapper::PGConn* conn) -> Result<std::vector<std::tuple<Oid, Oid>>> {
    std::vector<std::tuple<Oid, Oid>> ids;
    for (const auto& relname : kRelNames) {
      ids.push_back(VERIFY_RESULT((conn->FetchRow<pgwrapper::PGOid, pgwrapper::PGOid>(
          Format("SELECT oid, relfilenode FROM pg_class WHERE relname = '$0'", relname)))));
    }
    return ids;
  };

  auto alter_and_check = [&](const std::string& new_type, bool expect_reuse) {
    auto producer_ids_before = ASSERT_RESULT(get_rel_ids(producer_conn_.get()));
    auto consumer_ids_before = ASSERT_RESULT(get_rel_ids(consumer_conn_.get()));

    ASSERT_OK(producer_conn_->ExecuteFormat(
        "ALTER TABLE $0 ALTER COLUMN $1 TYPE $2", kTableName, kKeyColumnName, new_type));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    auto producer_ids_after = ASSERT_RESULT(get_rel_ids(producer_conn_.get()));
    auto consumer_ids_after = ASSERT_RESULT(get_rel_ids(consumer_conn_.get()));
    for (size_t i = 0; i < kRelNames.size(); ++i) {
      SCOPED_TRACE(Format("relation: $0, new type: $1", kRelNames[i], new_type));
      // A typmod-only change never rewrites the table, whatever the GUC says.
      const bool expect_unchanged = i == 0 || expect_reuse;
      ASSERT_EQ(expect_unchanged, producer_ids_before[i] == producer_ids_after[i]);
      ASSERT_EQ(expect_unchanged, consumer_ids_before[i] == consumer_ids_after[i]);
    }

    auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
        &producer_cluster_, namespace_name, /*schema_name=*/"", kTableName))));
    auto consumer_table = ASSERT_RESULT(GetConsumerTable(ASSERT_RESULT(GetYsqlTable(
        &consumer_cluster_, namespace_name, /*schema_name=*/"", kTableName))));
    ASSERT_OK(VerifyWrittenRecords(producer_table, consumer_table));
  };

  ASSERT_OK(producer_conn_->Execute(
      "SET yb_alter_type_reuse_expr_and_partial_indexes = on"));
  ASSERT_NO_FATALS(alter_and_check("varchar(20)", /*expect_reuse=*/true));

  // Only the source session turns the GUC off; the target keeps its default.
  ASSERT_OK(producer_conn_->Execute(
      "SET yb_alter_type_reuse_expr_and_partial_indexes = off"));
  ASSERT_NO_FATALS(alter_and_check("varchar(30)", /*expect_reuse=*/false));
}

TEST_F(XClusterDDLReplicationTest, BackupRestorePreservesEnumSortValue) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  auto param = XClusterDDLReplicationTestBase::kDefaultParams;
  param.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(param));
  {

    ASSERT_OK(producer_conn_->ExecuteFormat(R"(
        CREATE TYPE planets AS ENUM ( 'A', 'D' );
        ALTER TYPE planets ADD VALUE 'B' BEFORE 'D';
        ALTER TYPE planets ADD VALUE 'C' BEFORE 'D';
    )"));
    ASSERT_OK(producer_conn_->ExecuteFormat(R"(
        CREATE TABLE enum_table (c planets, PRIMARY KEY (c ASC));
        INSERT INTO enum_table (c) VALUES('D');
        INSERT INTO enum_table (c) VALUES('A');
    )"));
    // If we keep adding new nables before 'Z', we will run into enum label renumber
    // that is not yet supported in Yugabyte.
    ASSERT_OK(producer_conn_->ExecuteFormat(R"(
        CREATE TYPE overflow AS ENUM ( 'A', 'Z' );
        ALTER TYPE overflow ADD VALUE 'B' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'C' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'D' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'E' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'F' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'G' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'H' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'I' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'J' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'K' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'L' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'M' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'N' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'O' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'P' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'Q' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'R' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'S' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'T' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'U' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'V' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'W' BEFORE 'Z';
        ALTER TYPE overflow ADD VALUE 'X' BEFORE 'Z';
    )"));
    ASSERT_NOK_STR_CONTAINS(producer_conn_->ExecuteFormat(R"(
        ALTER TYPE overflow ADD VALUE 'Y' BEFORE 'Z';
    )"), "renumber enum labels is not yet supported");
    ASSERT_OK(producer_conn_->ExecuteFormat(R"(
        CREATE TYPE underflow AS ENUM ( 'A', 'Z' );
        ALTER TYPE underflow ADD VALUE 'Y' BEFORE 'Z';
        ALTER TYPE underflow ADD VALUE 'X' BEFORE 'Y';
        ALTER TYPE underflow ADD VALUE 'W' BEFORE 'X';
        ALTER TYPE underflow ADD VALUE 'V' BEFORE 'W';
        ALTER TYPE underflow ADD VALUE 'U' BEFORE 'V';
        ALTER TYPE underflow ADD VALUE 'T' BEFORE 'U';
        ALTER TYPE underflow ADD VALUE 'S' BEFORE 'T';
        ALTER TYPE underflow ADD VALUE 'R' BEFORE 'S';
        ALTER TYPE underflow ADD VALUE 'Q' BEFORE 'R';
        ALTER TYPE underflow ADD VALUE 'P' BEFORE 'Q';
        ALTER TYPE underflow ADD VALUE 'O' BEFORE 'P';
        ALTER TYPE underflow ADD VALUE 'N' BEFORE 'O';
        ALTER TYPE underflow ADD VALUE 'M' BEFORE 'N';
        ALTER TYPE underflow ADD VALUE 'L' BEFORE 'M';
        ALTER TYPE underflow ADD VALUE 'K' BEFORE 'L';
        ALTER TYPE underflow ADD VALUE 'J' BEFORE 'K';
        ALTER TYPE underflow ADD VALUE 'I' BEFORE 'J';
        ALTER TYPE underflow ADD VALUE 'H' BEFORE 'I';
        ALTER TYPE underflow ADD VALUE 'G' BEFORE 'H';
        ALTER TYPE underflow ADD VALUE 'F' BEFORE 'G';
        ALTER TYPE underflow ADD VALUE 'E' BEFORE 'F';
        ALTER TYPE underflow ADD VALUE 'D' BEFORE 'E';
        ALTER TYPE underflow ADD VALUE 'C' BEFORE 'D';
    )"));
    ASSERT_NOK_STR_CONTAINS(producer_conn_->ExecuteFormat(R"(
        ALTER TYPE underflow ADD VALUE 'B' BEFORE 'C';
    )"), "renumber enum labels is not yet supported");
  }

  auto GetEnumInfoAndOrderedRows =
      [&](Cluster& cluster) -> Result<std::pair<std::string, std::string>> {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(namespace_name));
    auto enum_info = Format("enum information:\n$0",
        VERIFY_RESULT(conn.FetchAllAsString(
        "SELECT typname, enumlabel, pg_enum.oid, enumsortorder FROM pg_enum "
        "JOIN pg_type ON pg_enum.enumtypid = pg_type.oid ORDER BY typname, enumlabel ASC;",
        ", ", "\n")));
    LOG(INFO) << enum_info;
    auto enum_table_c =
        VERIFY_RESULT(conn.FetchAllAsString(
        // WARNING: you need the enum_table.c here to avoid it referring to the result of c::text.
        "SELECT c::text FROM enum_table ORDER BY enum_table.c ASC;", ", ", "\n"));
    return std::make_pair(enum_info, enum_table_c);
  };

  std::string expected_enum_info;
  {
    auto [enum_info, rows] = ASSERT_RESULT(GetEnumInfoAndOrderedRows(producer_cluster_));
    expected_enum_info = enum_info;
    LOG(INFO) << "before we backup: " << rows;
  }

  // Backup then restore our database; in theory this should not affect anything.
  ASSERT_OK(BackupFromProducer());
  SetReplicationDirection(ReplicationDirection::BToA);
  ASSERT_OK(RestoreToConsumer());
  SetReplicationDirection(ReplicationDirection::AToB);

  {
    ASSERT_OK(producer_conn_->ExecuteFormat(R"(
        INSERT INTO enum_table (c) VALUES('C');
    )"));
  }

  // At this point, we have inserted D then A before the backup&restore then inserted C afterwards.
  {
    auto [enum_info, rows] = ASSERT_RESULT(GetEnumInfoAndOrderedRows(producer_cluster_));
    ASSERT_EQ(rows, "A\nC\nD");
    // Also check after restore the exact enum info (including enumsortorder) do not change.
    ASSERT_EQ(enum_info, expected_enum_info);
  }
}

TEST_F(XClusterDDLReplicationTest, TruncateTable) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Create a table with a sequence.
  const auto table_name = "tbl1";
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(id SERIAL PRIMARY KEY, col1 int)"));
  auto producer_table =
      ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, "", table_name));
  const auto insert_stmt = "INSERT INTO tbl1(col1) VALUES (generate_series($0, $1))";
  ASSERT_OK(producer_conn_->ExecuteFormat(insert_stmt, 0, 100));

  auto verify_data = [&]() -> Status {
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    const auto select_stmt = "SELECT * FROM tbl1 ORDER BY id";
    auto producer_rows = VERIFY_RESULT(producer_conn_->FetchAllAsString(select_stmt));
    auto consumer_rows = VERIFY_RESULT(consumer_conn_->FetchAllAsString(select_stmt));
    SCHECK_EQ(producer_rows, consumer_rows, IllegalState, "Rows do not match");

    const auto select_seq_val_stmt = "SELECT last_value, is_called FROM tbl1_id_seq";
    auto producer_seq_val = VERIFY_RESULT(producer_conn_->FetchRowAsString(select_seq_val_stmt));
    auto consumer_seq_val = VERIFY_RESULT(consumer_conn_->FetchRowAsString(select_seq_val_stmt));
    SCHECK_EQ(producer_seq_val, consumer_seq_val, IllegalState, "Sequence values do not match");
    return Status::OK();
  };

  ASSERT_OK(verify_data());

  // Make sure we cannot mix temp and non_temp tables;
  {
    ASSERT_OK(producer_conn_->Execute("CREATE TEMP TABLE tbl_tmp(id int)"));
    const auto expected_err_msg =
        "unsupported mix of temporary and permanent objects";
    ASSERT_NOK_STR_CONTAINS(
        producer_conn_->Execute("TRUNCATE TABLE tbl_tmp, tbl1"), expected_err_msg);
    ASSERT_NOK_STR_CONTAINS(
        producer_conn_->Execute("TRUNCATE TABLE tbl1, tbl_tmp"), expected_err_msg);
  }

  // But just truncate the temp table should work on each side independently.
  ASSERT_OK(producer_conn_->Execute("TRUNCATE TABLE tbl_tmp"));
  ASSERT_OK(consumer_conn_->Execute("CREATE TEMP TABLE tbl_tmp2(id int)"));
  ASSERT_OK(consumer_conn_->Execute("TRUNCATE TABLE tbl_tmp2"));

  // Pause DDL replication and run the truncate followed by insert.
  auto ddl_queue_table = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, xcluster::kDDLQueuePgSchemaName,
      xcluster::kDDLQueueTableName));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;

  // Truncate with a sequence restart.
  ASSERT_OK(producer_conn_->Execute("TRUNCATE TABLE tbl1 RESTART IDENTITY"));
  ASSERT_OK(producer_conn_->ExecuteFormat(insert_stmt, 200, 300));

  // Let the sequence table changes replicate first.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Unblock the DDL on target and make sure the sequence restart from the DDL does not
  // override the already replicated sequence values.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;

  ASSERT_OK(verify_data());
}

// A rewrite of a colocated table writes tombstones for its old indexes. They replicate to the
// target, which also replays the rewrite and writes its own.
TEST_F(XClusterDDLReplicationTest, RewriteColocatedTableWithIndex) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));
  for (auto* conn : {producer_conn_.get(), consumer_conn_.get()}) {
    // Use index-only scans, which read only the index rows.
    ASSERT_OK(conn->Execute("SET enable_seqscan = off"));
    ASSERT_OK(conn->Execute("SET enable_bitmapscan = off"));
  }
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE t (k int PRIMARY KEY, v int, w int)"));
  ASSERT_OK(producer_conn_->Execute("CREATE UNIQUE INDEX t_v ON t (v)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i, i FROM generate_series(1, 10) i"));
  ASSERT_OK(producer_conn_->Execute("TRUNCATE t"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t SELECT i, i, i FROM generate_series(11, 15) i"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE t ALTER COLUMN w TYPE bigint"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  for (auto* conn : {producer_conn_.get(), consumer_conn_.get()}) {
    ASSERT_EQ(
        ASSERT_RESULT(conn->FetchRows<int>("SELECT v FROM t WHERE v > 0")),
        (std::vector<int>{11, 12, 13, 14, 15}));
  }
}

// ANALYZE is not a DDL and is not replayed on the target. The target is told which relation was
// analyzed and marks it as needing an ANALYZE of its own, which the auto analyze service then
// performs. Sampling on the target is what keeps its statistics consistent with the data it has
// applied, and it is also what produces its extended statistics.
class XClusterDDLReplicationAnalyzeTestBase : public XClusterDDLReplicationTest {
 protected:

  static std::string StatsCountQuery(const std::string& table_name, bool inherited = false) {
    return Format(
        "SELECT count(*) FROM pg_stats WHERE schemaname = 'public' AND tablename = '$0'$1",
        table_name, inherited ? " AND inherited" : "");
  }

  Status WaitForTargetStats(const std::string& count_query, const std::string& description) {
    return WaitFor(
        [this, &count_query]() -> Result<bool> {
          return VERIFY_RESULT(consumer_conn_->FetchRow<int64_t>(count_query)) > 0;
        },
        MonoDelta::FromSeconds(120) * kTimeMultiplier, description);
  }

  Status CheckStatsAgree(const std::string& table_name, bool inherited = false) {
    const auto query = Format(
        "SELECT attname, n_distinct FROM pg_stats "
        "WHERE schemaname = 'public' AND tablename = '$0'$1 ORDER BY attname",
        table_name, inherited ? " AND inherited" : "");
    SCHECK_EQ(
        VERIFY_RESULT(consumer_conn_->FetchAllAsString(query)),
        VERIFY_RESULT(producer_conn_->FetchAllAsString(query)), IllegalState,
        Format("Statistics for $0 differ between the universes", table_name));
    return Status::OK();
  }

  Status CheckReplicationStillWorks() {
    const auto table_name = Format("tbl_after_$0", ++tables_created_after_hint_);
    RETURN_NOT_OK(
        producer_conn_->ExecuteFormat("CREATE TABLE $0(id int PRIMARY KEY)", table_name));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    SCHECK_EQ(
        VERIFY_RESULT(CountConsumerTables({table_name})), 1, IllegalState,
        Format("Expected $0, created after the hint, to replicate", table_name));
    return Status::OK();
  }

  int tables_created_after_hint_ = 0;
};

class XClusterDDLReplicationAutoAnalyzeTest : public XClusterDDLReplicationAnalyzeTestBase {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = true;
    // Keep the mutation reporting and persisting intervals low so the test does not have to wait
    // out the default ten second cycles.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_node_level_mutation_reporting_interval_ms) = 10;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cluster_level_mutation_persist_interval_ms) = 10;
    XClusterDDLReplicationTest::SetUp();
  }
};

TEST_F(XClusterDDLReplicationAutoAnalyzeTest, AnalyzeTriggersAutoAnalyzeOnTarget) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(id int PRIMARY KEY, col1 int, col2 text)"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO tbl1 SELECT g, g % 5, 'value' || (g % 7) FROM generate_series(1, 20) g"));
  ASSERT_OK(
      producer_conn_->Execute("CREATE TABLE tbl_part(id int, col1 int) PARTITION BY RANGE (id)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE tbl_part_1 PARTITION OF tbl_part FOR VALUES FROM (0) TO (10)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE tbl_part_2 PARTITION OF tbl_part FOR VALUES FROM (10) TO (20)"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO tbl_part SELECT g, g % 5 FROM generate_series(0, 19) g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(CountConsumerTables({"tbl1", "tbl_part", "tbl_part_1", "tbl_part_2"})), 4);

  const auto tbl1_stats_query = StatsCountQuery("tbl1");
  const auto parent_stats_query = StatsCountQuery("tbl_part", /* inherited */ true);

  // Writes arriving over xCluster bypass the pggate layer that counts mutations, so nothing has
  // made the target consider analyzing these tables.
  SleepFor(MonoDelta::FromSeconds(3) * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(producer_conn_->FetchRow<int64_t>(tbl1_stats_query)), 0);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(tbl1_stats_query)), 0);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(parent_stats_query)), 0);

  // The source analyzed it, so the target should now analyze its own copy.
  ASSERT_OK(producer_conn_->Execute("ANALYZE tbl1"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForTargetStats(tbl1_stats_query, "Waiting for auto analyze on the target"));
  ASSERT_OK(CheckStatsAgree("tbl1"));

  // Extended statistics are computed by the target's own ANALYZE, which is the point of triggering
  // one there rather than copying pg_statistic over.
  ASSERT_OK(producer_conn_->Execute(
      "CREATE STATISTICS tbl1_stats (dependencies) ON id, col1 FROM tbl1"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(producer_conn_->Execute("ANALYZE tbl1"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForTargetStats(
      "SELECT count(*) FROM pg_statistic_ext_data d JOIN pg_statistic_ext e ON e.oid = d.stxoid "
      "WHERE e.stxname = 'tbl1_stats'",
      "Waiting for extended statistics on the target"));

  // A partitioned table is sampled in two passes, so the parent's inherited statistics and each
  // leaf's own statistics both have to be refreshed on the target.
  ASSERT_OK(producer_conn_->Execute("ANALYZE tbl_part"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForTargetStats(
      parent_stats_query, "Waiting for inherited statistics on the target"));
  ASSERT_OK(CheckStatsAgree("tbl_part", /* inherited */ true));
  ASSERT_OK(WaitForTargetStats(
      StatsCountQuery("tbl_part_1"), "Waiting for leaf statistics on the target"));

  // A hint for a relation that cannot be found on the target is skipped
  // and doesn't stuck the replication.
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl_renamed(id int PRIMARY KEY)"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl_renamed SELECT g FROM generate_series(1, 10) g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_target_manual_override) = true;
  ASSERT_OK(consumer_conn_->Execute("ALTER TABLE tbl_renamed RENAME TO tbl_renamed_target"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_target_manual_override) = false;

  ASSERT_OK(producer_conn_->Execute("ANALYZE tbl_renamed"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(CheckReplicationStillWorks());
}

// The target's default configuration: the auto analyze infra is up so there is a service to
// report to, but auto analyze itself is off, so nothing acts on the hint yet.
class XClusterDDLReplicationAutoAnalyzeDisabledTest : public XClusterDDLReplicationAnalyzeTestBase {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    // Keep the persist interval low so that the test does not have to wait out the default ten
    // second cycle once it enables auto analyze.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cluster_level_mutation_persist_interval_ms) = 10;
    XClusterDDLReplicationTest::SetUp();
  }
};

TEST_F(XClusterDDLReplicationAutoAnalyzeDisabledTest, AnalyzeHintWhenAutoAnalyzeDisabled) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(id int PRIMARY KEY, col1 int)"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT g, g % 5 FROM generate_series(1, 20) g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto stats_query = StatsCountQuery("tbl1");
  const auto replicated_ddls_query =
      "SELECT count(*) FROM yb_xcluster_ddl_replication.replicated_ddls";
  // replicated_ddls rows are written locally on the target at a commit time that can be past the
  // xCluster safe time, so read them without the database level consistency.
  ASSERT_OK(consumer_conn_->Execute("SET yb_xcluster_consistency_level = tablet"));

  // Without the infra there is no auto analyze service to report to, so the hint is dropped. With
  // the infra up but auto analyze off the count is reported and the service holds it. Either way
  // the entry must be recorded as processed so that the queue does not retry it forever, and
  // neither may hold up replication.
  for (const bool enable_infra : {false, true}) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = enable_infra;
    SCOPED_TRACE(Format("ysql_enable_auto_analyze_infra = $0", enable_infra));

    const auto replicated_ddls_before =
        ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(replicated_ddls_query));
    ASSERT_OK(producer_conn_->Execute("ANALYZE tbl1"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_EQ(
        ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(replicated_ddls_query)),
        replicated_ddls_before + 1);
    ASSERT_OK(CheckReplicationStillWorks());
  }

  // The service holds the reported count without acting on it while auto analyze is off.
  SleepFor(MonoDelta::FromSeconds(3) * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(stats_query)), 0);

  // Enabling auto analyze drains the count reported while it was off, so the target catches up
  // without the source having to analyze again.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = true;
  ASSERT_OK(WaitForTargetStats(
      stats_query, "Waiting for auto analyze on the target after enabling it"));
}

// Tests that ANALYZEs captured while xCluster setup is still in progress don't break the setup
// and that none of their results go missing on the target.  In automatic mode the source starts
// capturing ANALYZE in ddl_queue at checkpoint time, but the target database only gets created
// later, by the restore, so the target has to read ddl_queue as of commit times from before its
// own copy of ddl_queue existed.
class XClusterDDLReplicationAnalyzeDuringSetupTest : public XClusterDDLReplicationAnalyzeTestBase {
 public:
  void SetUp() override {
    // The tests run ANALYZE by hand and check the results, so keep auto analyze off.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    ToggleDDLMode(/*use_legacy=*/!transactional_ddl_);
    TEST_SETUP_SUPER(XClusterDDLReplicationAnalyzeTestBase);
  }

 protected:
  static constexpr auto kCreateTableStmt = "CREATE TABLE tbl1(id int PRIMARY KEY, col1 int)";
  static constexpr int kNumAnalyzes = 2;

  // Legacy DDL mode by default. The Txn subfixture sets this to true for transactional DDL.
  bool transactional_ddl_ = false;

  // Runs ANALYZEs on the source after the checkpoint, both before and after the backup, and checks
  // that setup still completes.  The stats from before the backup must come over with the restore,
  // and the target must process the ANALYZEs from after the backup.
  void TestAnalyzeBeforeRestore() {
    if (!UseYbController()) {
      GTEST_SKIP() << "This test does not work with yb_backup.py";
    }
    auto params = XClusterDDLReplicationTestBase::kDefaultParams;
    params.start_yb_controller_servers = true;
    ASSERT_OK(SetUpClusters(params));

    ASSERT_OK(producer_conn_->Execute(kCreateTableStmt));
    ASSERT_OK(
        producer_conn_->Execute("INSERT INTO tbl1 SELECT g, g FROM generate_series(1, 10) g"));
    ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
    ASSERT_OK(AnalyzeOnSource(*producer_conn_, kNumAnalyzes));
    // Make the stats stale so that the target would get different ones if it analyzed on its own.
    ASSERT_OK(
        producer_conn_->Execute("INSERT INTO tbl1 SELECT g, g FROM generate_series(11, 30) g"));
    constexpr auto kStatsQuery =
        "SELECT reltuples, attname, n_distinct, histogram_bounds::text FROM pg_class "
        "JOIN pg_stats ON tablename = relname WHERE relname = 'tbl1' ORDER BY attname";
    const auto source_stats = ASSERT_RESULT(producer_conn_->FetchAllAsString(kStatsQuery));
    ASSERT_OK(BackupFromProducer());
    ASSERT_OK(AnalyzeOnSource(*producer_conn_, kNumAnalyzes));
    ASSERT_OK(RestoreToConsumer());
    ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchAllAsString(kStatsQuery)), source_stats);

    // This waits for the xCluster safe time, and the safe time can't move past a captured ANALYZE
    // until the handler runs it.  So once this returns, all the ANALYZEs got handled.
    ASSERT_OK(CreateReplicationFromCheckpoint());
    // Only the ANALYZEs after the backup get processed.  The restore brings the source's
    // replicated_ddls rows for the ones before it, so those are skipped.
    ASSERT_EQ(ASSERT_RESULT(CountAnalyzesProcessedByTarget(*consumer_conn_)), kNumAnalyzes);
    ASSERT_OK(CheckReplicationStillWorks());
  }

  // Runs num_analyzes ANALYZEs on the source that all get captured in ddl_queue.
  static Status AnalyzeOnSource(pgwrapper::PGConn& conn, int num_analyzes) {
    constexpr auto kCountQuery =
        "SELECT count(*) FROM yb_xcluster_ddl_replication.ddl_queue "
        "WHERE yb_data->>'command_tag' = 'ANALYZE'";
    // Only count what this call captures, since ddl_queue can already have ANALYZEs from an
    // earlier call.
    const auto captured_before = VERIFY_RESULT(conn.FetchRow<int64_t>(kCountQuery));
    // Each WaitFor attempt runs an ANALYZE and then checks if one got captured.  The first tries
    // can fail or get skipped until the tserver learns the source role from heartbeats.
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          WARN_NOT_OK(conn.Execute("ANALYZE tbl1"), "ANALYZE on the source failed");
          return VERIFY_RESULT(conn.FetchRow<int64_t>(kCountQuery)) > captured_before;
        },
        kTimeout, "Waiting for the source to capture ANALYZE"));
    for (int i = 1; i < num_analyzes; ++i) {
      RETURN_NOT_OK(conn.Execute("ANALYZE tbl1"));
    }
    return Status::OK();
  }

  // The handler writes the qualified table name, so the source's own rows that the restore brings
  // over don't count.
  static Result<int64_t> CountAnalyzesProcessedByTarget(pgwrapper::PGConn& conn) {
    // The target writes replicated_ddls locally, at times that can be past the xCluster safe time,
    // so read it at tablet level instead of at the safe time.
    RETURN_NOT_OK(conn.Execute("SET yb_xcluster_consistency_level = tablet"));
    return conn.FetchRow<int64_t>(
        "SELECT count(*) FROM yb_xcluster_ddl_replication.replicated_ddls "
        "WHERE yb_data->>'query' = 'ANALYZE public.tbl1'");
  }
};

TEST_F(XClusterDDLReplicationAnalyzeDuringSetupTest, AnalyzeBeforeRestore) {
  TestAnalyzeBeforeRestore();
}

// Runs TestAnalyzeBeforeRestore with transactional DDL, where pggate reads the catalog through a
// different path.
class XClusterDDLReplicationAnalyzeDuringSetupTxnTest
    : public XClusterDDLReplicationAnalyzeDuringSetupTest {
 public:
  XClusterDDLReplicationAnalyzeDuringSetupTxnTest() { transactional_ddl_ = true; }
};

TEST_F(XClusterDDLReplicationAnalyzeDuringSetupTxnTest, AnalyzeBeforeRestore) {
  TestAnalyzeBeforeRestore();
}

// Make sure we can run a variety of DDLs related to temp tables on both clusters.
TEST_F(XClusterDDLReplicationTest, TempTableDDLs) {
  ASSERT_OK(SetUpClustersAndReplication());

  master::GetUniverseReplicationResponsePB resp;
  ASSERT_OK(VerifyUniverseReplication(&resp));
  ASSERT_EQ(resp.entry().tables_size(), 2);  // ddl_queue + sequences_data

  auto test_temp_table = [&](pgwrapper::PGConn& conn) -> Status {
    RETURN_NOT_OK(conn.Execute("CREATE TEMP TABLE test_temp (id int PRIMARY KEY, name text)"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO test_temp VALUES (1, 'test')"));
    RETURN_NOT_OK(conn.Execute("CREATE INDEX ON test_temp (name)"));
    RETURN_NOT_OK(conn.Execute("ALTER TABLE test_temp ADD COLUMN age int"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO test_temp VALUES (2, 'test2', 25)"));
    RETURN_NOT_OK(conn.Execute("ALTER TABLE test_temp DROP COLUMN age"));
    RETURN_NOT_OK(conn.Execute("DROP TABLE test_temp"));

    return Status::OK();
  };

  LOG(INFO) << "Testing temp table on producer";
  ASSERT_OK(test_temp_table(*producer_conn_));

  LOG(INFO) << "Testing temp table on consumer";
  ASSERT_OK(test_temp_table(*consumer_conn_));

  ASSERT_OK(VerifyUniverseReplication(&resp));
  ASSERT_EQ(resp.entry().tables_size(), 2);
}

TEST_F(XClusterDDLReplicationTest, SetupReplicationWithMaterializedViews) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.num_producer_tablets = {1};
  params.num_consumer_tablets = {1};
  ASSERT_OK(SetUpClusters(params));

  // Create materialized views on both clusters before setting up replication.
  std::shared_ptr<client::YBTable> producer_mv;
  std::shared_ptr<client::YBTable> consumer_mv;
  ASSERT_OK(RunOnBothClusters([&](Cluster* cluster) -> Status {
    return WriteWorkload(0, 5, cluster, producer_table_->name());
  }));
  ASSERT_OK(
      producer_client()->OpenTable(
          ASSERT_RESULT(CreateMaterializedView(producer_cluster_, producer_table_->name())),
          &producer_mv));
  ASSERT_OK(
      consumer_client()->OpenTable(
          ASSERT_RESULT(CreateMaterializedView(consumer_cluster_, consumer_table_->name())),
          &consumer_mv));
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());

  // Validate replication of the materialized view.
  ASSERT_OK(InsertRowsInProducer(5, 15));  // Should not show up in the materialized view yet.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto producer_rows = ASSERT_RESULT(producer_conn_->FetchRow<pgwrapper::PGUint64>(
      Format("SELECT * FROM $0", producer_mv->name().table_name())));
  auto consumer_rows = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGUint64>(
      Format("SELECT * FROM $0", consumer_mv->name().table_name())));
  ASSERT_EQ(producer_rows, consumer_rows);
  ASSERT_EQ(producer_rows, 5);

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "REFRESH MATERIALIZED VIEW $0", producer_mv->name().table_name()));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  producer_rows = ASSERT_RESULT(producer_conn_->FetchRow<pgwrapper::PGUint64>(
      Format("SELECT * FROM $0", producer_mv->name().table_name())));
  consumer_rows = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGUint64>(
      Format("SELECT * FROM $0", consumer_mv->name().table_name())));
  ASSERT_EQ(producer_rows, consumer_rows);
  ASSERT_EQ(producer_rows, 15);
}

TEST_F(XClusterDDLReplicationTest, MatViewWithIndex) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE base_tbl(a int PRIMARY KEY, b text)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO base_tbl VALUES (1,'x'),(2,'y'),(3,'z')"));

  ASSERT_OK(producer_conn_->Execute(
      "CREATE MATERIALIZED VIEW mat_view AS SELECT a, b FROM base_tbl WHERE a > 1"));
  ASSERT_OK(producer_conn_->Execute("CREATE UNIQUE INDEX mat_view_b_key ON mat_view(b)"));
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW mat_view"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  auto consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  ASSERT_EQ(producer_rows, consumer_rows);

  // Write more rows and reverify.
  ASSERT_OK(producer_conn_->Execute("INSERT INTO base_tbl VALUES (4,'a'),(5,'b'),(6,'c')"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // No refresh occurred, so the rows should still all be the same.
  auto new_producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  auto new_consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  ASSERT_EQ(new_producer_rows, new_consumer_rows);
  ASSERT_EQ(consumer_rows, new_consumer_rows);

  // Refresh and verify.
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW mat_view"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  new_producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  new_consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY b"));
  ASSERT_EQ(new_producer_rows, new_consumer_rows);
  ASSERT_NE(new_consumer_rows, consumer_rows);
  LOG(INFO) << "old_consumer_rows: " << consumer_rows;
  LOG(INFO) << "new_consumer_rows: " << new_consumer_rows;
}

TEST_F(XClusterDDLReplicationTest, MatViewWithColocation) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE base_table(a int PRIMARY KEY)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO base_table VALUES (1),(2),(3)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE MATERIALIZED VIEW coloc_mv AS SELECT * FROM base_table WHERE a >= 2 WITH DATA"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"));
  auto consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"));
  ASSERT_EQ(producer_rows, consumer_rows);

  // Delete some rows and refresh.
  ASSERT_OK(producer_conn_->Execute("DELETE FROM base_table WHERE a = 2"));
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW coloc_mv"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"));
  consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"));
  ASSERT_EQ(producer_rows, consumer_rows);
  ASSERT_EQ(consumer_rows, "3");

  // Test REFRESH WITH NO DATA.
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW coloc_mv WITH NO DATA"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_NOK_STR_CONTAINS(
      producer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"),
      "has not been populated");
  ASSERT_NOK_STR_CONTAINS(
      consumer_conn_->FetchAllAsString("SELECT * FROM coloc_mv ORDER BY a"),
      "has not been populated");
}

TEST_F(XClusterDDLReplicationTest, MatViewWithPartitions) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE base_table(a int PRIMARY KEY, b text) PARTITION BY RANGE (a)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE p1 PARTITION OF base_table FOR VALUES FROM (1) TO (5)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE p2 PARTITION OF base_table FOR VALUES FROM (5) TO (10)"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO base_table SELECT i, 'v' || i FROM generate_series(1,9) i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->Execute(
      "CREATE MATERIALIZED VIEW pmv AS SELECT a, b FROM base_table WHERE a % 2 = 0"));
  ASSERT_OK(producer_conn_->Execute("CREATE INDEX pmv_b_idx ON pmv(b)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW pmv"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM pmv ORDER BY b"));
  auto consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM pmv ORDER BY b"));
  ASSERT_EQ(producer_rows, consumer_rows);

  // Test rename and drop.
  ASSERT_OK(producer_conn_->Execute("ALTER MATERIALIZED VIEW pmv RENAME TO pmv_renamed"));
  // Delete some rows.
  ASSERT_OK(producer_conn_->Execute("DELETE FROM base_table WHERE a = 2 OR a = 8"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // Rows should not have changed.
  consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM pmv_renamed ORDER BY b"));
  ASSERT_EQ(producer_rows, consumer_rows);

  // Refresh and verify.
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW pmv_renamed"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  producer_rows =
      ASSERT_RESULT(producer_conn_->FetchAllAsString("SELECT * FROM pmv_renamed ORDER BY b"));
  consumer_rows =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM pmv_renamed ORDER BY b"));
  ASSERT_EQ(producer_rows, consumer_rows);

  // Drop and verify.
  ASSERT_OK(producer_conn_->Execute("DROP MATERIALIZED VIEW pmv_renamed"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify the materialized view is gone on the consumer.
  ASSERT_NOK(consumer_conn_->FetchAllAsString("SELECT * FROM pmv_renamed ORDER BY b"));
}

class XClusterDDLReplicationMatViewTest : public XClusterDDLReplicationTest {
 public:
  // Creates base_tbl and mat_view on the source and waits for them to replicate.
  Status CreateMatViewAndVerify(bool with_unique_index) {
    RETURN_NOT_OK(producer_conn_->Execute("CREATE TABLE base_tbl(a int PRIMARY KEY, b text)"));
    RETURN_NOT_OK(producer_conn_->Execute("INSERT INTO base_tbl VALUES (1,'x'),(2,'y'),(3,'z')"));
    RETURN_NOT_OK(producer_conn_->Execute(
        "CREATE MATERIALIZED VIEW mat_view AS SELECT a, b FROM base_tbl WHERE a > 1"));
    if (with_unique_index) {
      RETURN_NOT_OK(producer_conn_->Execute("CREATE UNIQUE INDEX mat_view_a_key ON mat_view(a)"));
    }
    return VerifyMatViewRows("create");
  }

  // Runs the statements on the source, then checks mat_view matches on both sides.
  Status RefreshMatViewAndVerify(
      const std::vector<std::string>& statements, const std::string& step_name) {
    for (const auto& statement : statements) {
      RETURN_NOT_OK(producer_conn_->Execute(statement));
    }
    return VerifyMatViewRows(step_name);
  }

  Status VerifyMatViewRows(const std::string& step_name) {
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    const auto kSelectMatViewRows = "SELECT * FROM mat_view ORDER BY a";
    auto producer_rows = VERIFY_RESULT(producer_conn_->FetchAllAsString(kSelectMatViewRows));
    auto consumer_rows = VERIFY_RESULT(consumer_conn_->FetchAllAsString(kSelectMatViewRows));
    LOG(INFO) << "mat_view rows after " << step_name << ": " << producer_rows;
    SCHECK_EQ(
        producer_rows, consumer_rows, IllegalState,
        Format("mat_view rows differ after $0", step_name));
    return Status::OK();
  }

  // Makes postgres on both clusters believe a major version upgrade is in progress or not.
  Status SetUpgradeInProgress(bool in_progress) {
    // The only supported compatibility mode is upgrading from PG11.
    constexpr int32_t kUpgradeCompatibilityVersion = 11;
    const int32_t version = in_progress ? kUpgradeCompatibilityVersion : 0;
    RETURN_NOT_OK(SET_FLAG(ysql_yb_major_version_upgrade_compatibility, version));
    return WaitFor(
        [&]() -> Result<bool> {
          auto value = VERIFY_RESULT(
              consumer_conn_->FetchRow<std::string>("SHOW yb_major_version_upgrade_compatibility"));
          return value == std::to_string(version);
        },
        kTimeout, "Wait for postgres to reload yb_major_version_upgrade_compatibility");
  }
};

TEST_F(XClusterDDLReplicationMatViewTest, RefreshMatViewConcurrently) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateMatViewAndVerify(/*with_unique_index=*/true));

  // CONCURRENTLY performs some nested DDLs, ensure that we can handle it.
  ASSERT_OK(RefreshMatViewAndVerify(
      {"INSERT INTO base_tbl VALUES (4,'w')", "DELETE FROM base_tbl WHERE a = 2",
       "REFRESH MATERIALIZED VIEW CONCURRENTLY mat_view"},
      "concurrent refresh"));

  // Same, but the REFRESH is not a top level command.
  ASSERT_OK(RefreshMatViewAndVerify(
      {"INSERT INTO base_tbl VALUES (5,'v')",
       "DO $$ BEGIN REFRESH MATERIALIZED VIEW CONCURRENTLY mat_view; END $$"},
      "nested concurrent refresh"));
}

// Ensure the target respects the source's yb_refresh_matview_in_place setting.
TEST_F(XClusterDDLReplicationMatViewTest, RefreshMatViewWithInPlaceDefault) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) = "yb_refresh_matview_in_place=true";
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateMatViewAndVerify(/*with_unique_index=*/false));

  ASSERT_OK(RefreshMatViewAndVerify(
      {"SET yb_refresh_matview_in_place = false", "INSERT INTO base_tbl VALUES (4,'w')",
       "REFRESH MATERIALIZED VIEW mat_view", "RESET yb_refresh_matview_in_place"},
      "rewrite refresh"));

  ASSERT_OK(RefreshMatViewAndVerify(
      {"SET yb_refresh_matview_in_place = true", "INSERT INTO base_tbl VALUES (5,'v')",
       "REFRESH MATERIALIZED VIEW mat_view", "RESET yb_refresh_matview_in_place"},
      "explicit in-place refresh"));

  ASSERT_OK(RefreshMatViewAndVerify(
      {"DELETE FROM base_tbl WHERE a = 2", "REFRESH MATERIALIZED VIEW mat_view"},
      "default in-place refresh"));
}

TEST_F(XClusterDDLReplicationMatViewTest, RefreshMatViewRewriteDuringTargetUpgrade) {
  // Simulate an upgrade scenario where a matview is refreshed on the source via table rewrite, but
  // the target is in the middle of an upgrade, and can't follow the table rewrite path.
  // Ensure that this REFRESH is blocked until the upgrade completes (similar to CREATE TABLE).

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateMatViewAndVerify(/*with_unique_index=*/false));

  // The upgrade flag is process wide, so capture the rewrite on the source first with replication
  // paused, then flip the flag before the target gets to replay it.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/false));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO base_tbl VALUES (4,'w')"));
  ASSERT_OK(producer_conn_->Execute("REFRESH MATERIALIZED VIEW mat_view"));
  ASSERT_OK(SetUpgradeInProgress(true));

  // The target should reject the rewrite and leave the materialized view as is.
  StringWaiterLogSink rejected_log_sink(
      "cannot rewrite materialized view \"mat_view\" during a YSQL major version upgrade");
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));
  ASSERT_OK(rejected_log_sink.WaitFor(kTimeout));

  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchAllAsString("SELECT * FROM mat_view ORDER BY a")),
      "2, y; 3, z");

  // Once the upgrade is over the rewrite can go through.
  ASSERT_OK(SetUpgradeInProgress(false));
  ASSERT_OK(VerifyMatViewRows("rewrite refresh after upgrade"));
}

class XClusterTargetBlockingTest : public XClusterDDLReplicationTest {
 public:
  void SetUp() override {
    TEST_SETUP_SUPER(XClusterDDLReplicationTest);
    ASSERT_OK(SetUpClustersAndReplication());

    ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(a int, b text)"));
    ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl2(a int, b text)"));
    ASSERT_OK(producer_conn_->Execute("CREATE MATERIALIZED VIEW test_mv1 AS SELECT a FROM tbl1"));
    ASSERT_OK(producer_conn_->Execute("CREATE MATERIALIZED VIEW test_mv2 AS SELECT a FROM tbl1"));
    ASSERT_OK(producer_conn_->Execute("CREATE SEQUENCE test_sequence1"));
    ASSERT_OK(producer_conn_->Execute("CREATE SEQUENCE test_sequence2"));

    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }

  // These should all be valid regardless of whether the preceding DDLs in this list failed.
  const std::vector<std::string> kDisallowedDDLs = {
      "CREATE TABLE new_test_table (id int PRIMARY KEY, name text)",
      "CREATE INDEX ON tbl1 (b)",
      "ALTER TABLE tbl1 ADD COLUMN age int",
      "ALTER TABLE tbl1 ADD PRIMARY KEY (a)",
      "ALTER TABLE tbl1 DROP COLUMN b",
      "TRUNCATE TABLE tbl1",
      "DROP TABLE tbl2 CASCADE",

      "CREATE MATERIALIZED VIEW new_mv AS SELECT * FROM tbl1",
      "REFRESH MATERIALIZED VIEW test_mv1",
      "ALTER MATERIALIZED VIEW test_mv2 RENAME TO test_mv_renamed",
      "DROP MATERIALIZED VIEW IF EXISTS test_mv1",

      "CREATE SEQUENCE new_test_sequence",
      "ALTER SEQUENCE test_sequence1 START WITH 10000",
      "ALTER SEQUENCE test_sequence1 RESTART WITH 20000",
      "DROP SEQUENCE test_sequence2",

      "CREATE TYPE new_test_type AS ENUM ('A', 'B')",
      "CREATE SCHEMA new_test_schema",
  };

  // Precondition: ddl is from kDisallowedDDLs.
  bool DdlCreatesDocdbTable(const std::string& ddl) {
    return ddl.contains("CREATE TABLE") || ddl.contains("CREATE INDEX") ||
           ddl.contains("ADD PRIMARY KEY") || ddl.contains("CREATE MATERIALIZED VIEW") ||
           ddl.contains("REFRESH MATERIALIZED VIEW") || ddl.contains("TRUNCATE TABLE");
  }
};

// Validate that the user cannot run arbitrary DDLs on the target cluster when in automatic mode.
TEST_F(XClusterTargetBlockingTest, DdlsOnTarget) {
  constexpr auto kExpectedErrorMsg =
      "forbidden on a database that is the target of automatic mode xCluster "
      "replication";

  for (const auto& ddl : kDisallowedDDLs) {
    LOG(INFO) << "Executing: " << ddl;
    if (ddl.contains("CREATE INDEX") || ddl.contains("TRUNCATE TABLE")) {
      // TODO(#28135): Create index creates a DocDB table before making pg catalog changes causing
      // it to fail with a bootstrapping error.  Ditto for TRUNCATE TABLE.
      ASSERT_NOK(consumer_conn_->Execute(ddl));
    } else {
      ASSERT_NOK_STR_CONTAINS(consumer_conn_->Execute(ddl), kExpectedErrorMsg);
    }
  }

  // Ensure sequence-altering DDLs (including DROP) did not modify sequences_data.
  auto sequence_next = ASSERT_RESULT(
      producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT nextval('test_sequence1')"));
  EXPECT_LT(sequence_next, 100);
  EXPECT_OK(producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT nextval('test_sequence2')"));
}

// With manual mode we should be able to execute DDLs except those that create new DocDB Tables.
TEST_F(XClusterTargetBlockingTest, DdlsOnTargetManualMode) {
  ASSERT_OK(consumer_conn_->Execute(
      "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication TO TRUE"));

  for (const auto& ddl : kDisallowedDDLs) {
    LOG(INFO) << "Executing: " << ddl;
    // ALTER SEQUENCE ... RESTART cannot be run in manual mode because it tries to execute a
    // sequence manipulation function, which cannot be overridden using manual mode (it is not
    // passed the status of that mode).
    if (DdlCreatesDocdbTable(ddl) || ddl.contains("RESTART")) {
      EXPECT_NOK(consumer_conn_->Execute(ddl));
    } else {
      EXPECT_OK(consumer_conn_->Execute(ddl));
    }
  }
}

// Using the override gflag, DDLs that do not create DocDB tables can be run on the target cluster
// in automatic mode.
TEST_F(XClusterTargetBlockingTest, DdlsOnTargetGflagOverride) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_target_manual_override) = true;

  for (const auto& ddl : kDisallowedDDLs) {
    LOG(INFO) << "Executing: " << ddl;
    if (DdlCreatesDocdbTable(ddl)) {
      EXPECT_NOK(consumer_conn_->Execute(ddl));
    } else {
      EXPECT_OK(consumer_conn_->Execute(ddl));
    }
  }
}

TEST_F(XClusterTargetBlockingTest, SequenceBumpsOnTarget) {
  // All sequence manipulation functions work on the source:
  EXPECT_OK(producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT nextval('test_sequence1')"));
  EXPECT_OK(producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT currval('test_sequence1')"));
  EXPECT_OK(producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT lastval()"));
  EXPECT_OK(
      producer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT setval('test_sequence1', 1, true)"));

  // But non-read-only sequence manipulation functions do not work on the target:
  ASSERT_NOK_STR_CONTAINS(
      consumer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT nextval('test_sequence1')"),
      "Sequence manipulation functions are forbidden");
  ASSERT_NOK_STR_CONTAINS(
      consumer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT setval('test_sequence1', 1, true)"),
      "Sequence manipulation functions are forbidden");
  // {curr,last}val give errors unless nextval has been successfully called in the current session

  // Verify manual override works.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_target_manual_override) = true;
  ASSERT_OK(consumer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT nextval('test_sequence1')"));
  ASSERT_OK(
      consumer_conn_->FetchRow<pgwrapper::PGUint64>("SELECT setval('test_sequence1', 1, true)"));
}

TEST_F(XClusterTargetBlockingTest, DmlsOnTarget) {
  constexpr auto kExpectedErrorMsg =
      "Data modification is forbidden on database that is the target of a transactional xCluster "
      "replication";

  auto ddl = "INSERT INTO tbl1 VALUES (1, 'foo')";
  ASSERT_NOK_STR_CONTAINS(consumer_conn_->Execute(ddl), kExpectedErrorMsg);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_target_manual_override) = true;
  ASSERT_OK(consumer_conn_->Execute(ddl));
}

// Make sure we can run ANALYZE on both clusters.
TEST_F(XClusterDDLReplicationTest, Analyze) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(a int)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO tbl1 SELECT i FROM generate_series(1, 10) as i"));
  ASSERT_OK(
      producer_conn_->Execute("INSERT INTO tbl1 SELECT 100 FROM generate_series(1, 10) as i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto perform_analyze = [](pgwrapper::PGConn& conn) -> Result<std::string> {
    RETURN_NOT_OK(conn.Execute("ANALYZE tbl1"));
    return conn.FetchAllAsString(
        "SELECT attname, avg_width, most_common_vals::text, most_common_freqs::text, "
        "histogram_bounds::text FROM pg_catalog.pg_stats WHERE tablename = 'tbl1'");
  };

  auto producer_data = ASSERT_RESULT(perform_analyze(*producer_conn_));
  ASSERT_EQ(producer_data, "a, 4, {100}, {0.5}, {1,2,3,4,5,6,7,8,9,10}");
  auto consumer_data = ASSERT_RESULT(perform_analyze(*consumer_conn_));

  ASSERT_EQ(consumer_data, producer_data);
}

TEST_F(XClusterDDLReplicationTest, BasicDdlTableCleanup) {
  google::SetVLOGLevel("xcluster*", 2);  // Enable VLOGs we are going to wait for.
  auto wait_for_new_cleanup_to_start = [](bool is_source) -> Status {
    return RegexWaiterLogSink(Format(
                                  ".*Attempting to clean up DDL replication tables for namespace "
                                  ".*; is_source: $0 is_target: $1.*",
                                  is_source, !is_source))
        .WaitFor(kTimeout);
  };

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_cleanup_tables_frequency_secs) = 5 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_tables_retention_secs) = 10000;

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_2 (key int PRIMARY KEY);"));
  const int kNumOfDdls = 2;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  // At this point, ddl_queue should have kNumOfDdls rows, one for each of the DDLs above.
  // replicated_ddls should likewise have kNumOfDdls on the producer and kNumOfDdls + 1 on the
  // consumer (there is an extra special row created on the consumer).

  ASSERT_OK(consumer_conn_->Execute("SET yb_xcluster_consistency_level = tablet"));
  auto measure_ddl_queue_size = [&](pgwrapper::PGConn& conn) -> Result<int64_t> {
    return conn.FetchRow<int64_t>("SELECT count(*) FROM yb_xcluster_ddl_replication.ddl_queue");
  };
  auto measure_replicated_ddls_size = [&](pgwrapper::PGConn& conn) -> Result<int64_t> {
    return conn.FetchRow<int64_t>(
        "SELECT count(*) FROM yb_xcluster_ddl_replication.replicated_ddls");
  };

  // Have the cleanup task run on both sides then see if it has incorrectly removed recent records.
  // We wait for two runs to start to make sure (assuming no overlap) a run started after this point
  // finishes.
  ASSERT_OK(wait_for_new_cleanup_to_start(false));
  ASSERT_OK(wait_for_new_cleanup_to_start(false));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  EXPECT_EQ(ASSERT_RESULT(measure_ddl_queue_size(*producer_conn_)), kNumOfDdls);
  EXPECT_EQ(ASSERT_RESULT(measure_ddl_queue_size(*consumer_conn_)), kNumOfDdls);
  EXPECT_EQ(ASSERT_RESULT(measure_replicated_ddls_size(*producer_conn_)), kNumOfDdls);
  EXPECT_EQ(ASSERT_RESULT(measure_replicated_ddls_size(*consumer_conn_)), kNumOfDdls + 1);

  // Repeat but with very low "old" definition so it should remove our recent records.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_tables_retention_secs) = 1;
  ASSERT_OK(wait_for_new_cleanup_to_start(false));
  ASSERT_OK(wait_for_new_cleanup_to_start(false));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  EXPECT_EQ(ASSERT_RESULT(measure_ddl_queue_size(*producer_conn_)), 0);
  EXPECT_EQ(ASSERT_RESULT(measure_ddl_queue_size(*consumer_conn_)), 0);
  EXPECT_EQ(ASSERT_RESULT(measure_replicated_ddls_size(*producer_conn_)), 0);
  EXPECT_EQ(ASSERT_RESULT(measure_replicated_ddls_size(*consumer_conn_)), 1);
}

TEST_F(XClusterDDLReplicationTest, DdlTableCleaningDuringPause) {
  google::SetVLOGLevel("xcluster*", 2);  // Enable VLOGs we are going to wait for.
  auto wait_for_new_cleanup_to_start = [](bool is_source) -> Status {
    return RegexWaiterLogSink(Format(
                                  ".*Attempting to clean up DDL replication tables for namespace "
                                  ".*; is_source: $0 is_target: $1.*",
                                  is_source, !is_source))
        .WaitFor(kTimeout);
  };

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Pause replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, false /* is_enabled */));

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_1 (key int PRIMARY KEY);"));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table_2 (key int PRIMARY KEY);"));

  // Let the cleaner remove the DDLs we just created from the ddl_queue table.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_cleanup_tables_frequency_secs) = 5 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_tables_retention_secs) = 0;
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  // Stop the cleaner from cleaning more.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_tables_retention_secs) = 10000;
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  ASSERT_OK(wait_for_new_cleanup_to_start(true));
  ASSERT_OK(wait_for_new_cleanup_to_start(false));
  ASSERT_OK(wait_for_new_cleanup_to_start(false));

  // Resume replication.
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, true /* is_enabled */));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify the DDLs were replicated on the consumer in spite of the cleaning.
  ASSERT_OK(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM test_table_1;"));
  ASSERT_OK(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM test_table_2;"));
}

TEST_F(XClusterDDLReplicationTest, CreateTableAs) {
  ASSERT_OK(SetUpClustersAndReplication());

  const std::string kSourceTable = "source_table_for_ctas";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0(key int PRIMARY KEY, value text)", kSourceTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, 'value_' || i FROM generate_series(1, 50) as i;", kSourceTable));

  auto VerifyRowCount = [&](const std::string& table_name, int64_t expected_row_count) {
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    auto producer_row_count = ASSERT_RESULT(producer_conn_->FetchRow<int64_t>(
        Format("SELECT COUNT(*) FROM $0", table_name)));
    ASSERT_EQ(producer_row_count, expected_row_count);
    auto consumer_row_count = ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(
        Format("SELECT COUNT(*) FROM $0", table_name)));
    ASSERT_EQ(consumer_row_count, expected_row_count);
  };

  auto InsertAndVerify = [&](const std::string& table_name, int64_t initial_row_count) {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 (key, value) SELECT i, 'value_' || i FROM generate_series(51, 55) as i;",
        table_name));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

    VerifyRowCount(table_name, initial_row_count + 5);
    ASSERT_OK(VerifyWrittenRecords({table_name}));
  };

  // Basic CTAS.
  const std::string kNewTableCase1 = "new_table_from_ctas";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 AS SELECT * FROM $1 WHERE key > 30", kNewTableCase1, kSourceTable));
  VerifyRowCount(kNewTableCase1, 20);
  ASSERT_OK(VerifyWrittenRecords({kNewTableCase1}));
  InsertAndVerify(kNewTableCase1, /*initial_row_count=*/20);

  // CTAS with WITH NO DATA.
  const std::string kNewTableCase2 = "new_table_no_data";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 AS SELECT * FROM $1 WITH NO DATA", kNewTableCase2, kSourceTable));
  VerifyRowCount(kNewTableCase2, 0);
  InsertAndVerify(kNewTableCase2, /*initial_row_count=*/0);

  // CTAS from JOIN.
  const std::string kSourceJoinTable = "source_join_table";
  const std::string kNewTableCase3 = "new_table_from_join";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0(fkey int PRIMARY KEY)", kSourceJoinTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT * FROM generate_series(1, 10);", kSourceJoinTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 AS SELECT s1.key, s1.value FROM $1 s1 JOIN $2 s2 ON s1.key = s2.fkey",
      kNewTableCase3, kSourceTable, kSourceJoinTable));
  VerifyRowCount(kNewTableCase3, 10);
  ASSERT_OK(VerifyWrittenRecords({kNewTableCase3}));
  InsertAndVerify(kNewTableCase3, /*initial_row_count=*/10);

  // Basic SELECT INTO.
  const std::string kIntoTableCase1 = "new_table_from_select_into";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "SELECT * INTO $0 FROM $1 WHERE key > 30", kIntoTableCase1, kSourceTable));
  VerifyRowCount(kIntoTableCase1, 20);
  ASSERT_OK(VerifyWrittenRecords({kIntoTableCase1}));
  InsertAndVerify(kIntoTableCase1, /*initial_row_count=*/20);

  // SELECT INTO from JOIN.
  const std::string kIntoTableCase3 = "new_table_from_select_into_join";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "SELECT s1.key, s1.value INTO $0 FROM $1 s1 JOIN $2 s2 ON s1.key = s2.fkey",
      kIntoTableCase3, kSourceTable, kSourceJoinTable));
  VerifyRowCount(kIntoTableCase3, 10);
  ASSERT_OK(VerifyWrittenRecords({kIntoTableCase3}));
  InsertAndVerify(kIntoTableCase3, /*initial_row_count=*/10);
}

// pg_duckdb gets the columns of CREATE TABLE AS ... read_parquet() by planning the query through
// DuckDB. The target replays the DDL without running the query, so pg_duckdb must still plan it
// there; otherwise the target table gets placeholder columns such as duckdb.row.
TEST_F(XClusterDDLReplicationTest, YB_DISABLE_TEST_IN_SANITIZERS(PgDuckdbCreateTableAs)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_pg_duckdb) = true;
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    return conn.Execute("CREATE EXTENSION pg_duckdb");
  }));
  ASSERT_OK(
      CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());

  // Both universes run on this host, so the target can read the file the source wrote.
  const auto parquet_path = JoinPathSegments(GetTestDataDirectory(), "ctas.parquet");
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "COPY (SELECT i AS id, 'name_' || i AS name FROM generate_series(1, 10) i) TO '$0'",
      parquet_path));

  const std::vector<std::pair<std::string, std::string>> kCases = {
      {"ctas_star", "SELECT * FROM read_parquet('$0')"},
      {"ctas_uncast", "SELECT r['name'] AS name FROM read_parquet('$0') r"},
  };
  for (const auto& [table, query] : kCases) {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0 AS $1", table, Format(query, parquet_path)));
  }
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  for (const auto& [table, _] : kCases) {
    const auto columns_query = Format(
        "SELECT attname, format_type(atttypid, atttypmod) FROM pg_attribute "
        "WHERE attrelid = '$0'::regclass AND attnum > 0 AND NOT attisdropped ORDER BY attnum",
        table);
    auto producer_columns = ASSERT_RESULT(producer_conn_->FetchAllAsString(columns_query));
    auto consumer_columns = ASSERT_RESULT(consumer_conn_->FetchAllAsString(columns_query));
    ASSERT_STR_NOT_CONTAINS(producer_columns, "duckdb.");
    ASSERT_EQ(producer_columns, consumer_columns) << table;

    const auto rows_query = Format("SELECT * FROM $0 ORDER BY 1", table);
    auto producer_rows = ASSERT_RESULT(producer_conn_->FetchAllAsString(rows_query));
    ASSERT_EQ(producer_rows, ASSERT_RESULT(consumer_conn_->FetchAllAsString(rows_query))) << table;
  }
}

// Verify pg_partman + pg_cron + Switchover works.
TEST_F(XClusterDDLReplicationSwitchoverTest, PartmanExtension) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_pg_cron) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) = "cron.yb_job_list_refresh_interval=10";

  ASSERT_OK(SetUpClusters());
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    RETURN_NOT_OK(conn.Execute("CREATE SCHEMA partman"));
    RETURN_NOT_OK(conn.Execute("CREATE EXTENSION pg_partman WITH SCHEMA partman"));
    RETURN_NOT_OK(conn.Execute("CREATE EXTENSION pg_cron"));
    return Status::OK();
  }));
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());

  ASSERT_RESULT(producer_conn_->Fetch(R"#(
    SELECT cron.schedule(
        'Run maintenance job',
        '5 seconds',
        'SELECT partman.run_maintenance()'
    );)#"));

  ASSERT_OK(producer_conn_->Execute(R"#(
    CREATE TABLE orders(
      order_id SERIAL,
      order_date DATE NOT NULL,
      customer_id INT) PARTITION BY RANGE (order_date);)#"));

  ASSERT_OK(producer_conn_->FetchAllAsString(R"#(
    SELECT partman.create_parent(
      p_parent_table => 'public.orders',
      p_control => 'order_date',
      p_type => 'native',
      p_interval => 'monthly',
      p_premake => 1);)#"));

  // On pg_partman's native path, the default in release builds, create_parent also creates a
  // default partition.
  const auto native = ASSERT_RESULT(producer_conn_->FetchRow<bool>(
      "SELECT pg_catalog.yb_pg_partman_check_native_txn_ddl_and_locks()"));
  int64_t expected_table_count = native ? 5 : 4;

  auto validate_table_count = [this, &expected_table_count]() {
    const auto select_table_names =
        "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema='public'";

    ASSERT_OK(LoggedWaitFor(
        [this, select_table_names, expected_table_count]() -> Result<bool> {
          auto table_count = VERIFY_RESULT(producer_conn_->FetchRow<int64_t>(select_table_names));
          return table_count == expected_table_count;
          // Wait for 3x the cron job interval.
        },
        MonoDelta::FromMinutes(3),
        Format("Wait for Producer table count to be $0", expected_table_count)));

    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    auto table_count = ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(select_table_names));
    ASSERT_EQ(table_count, expected_table_count);
  };

  ASSERT_NO_FATALS(validate_table_count());

  // Insert some data into the table and verify it is replicated.
  const auto select_data = "SELECT customer_id FROM orders ORDER BY order_date";
  // pg_partman premakes ahead of the highest order_date, not ahead of the clock. On the last day
  // of a month current_date + 1 lands in the next partition, dropping the premade count to zero,
  // so run_maintenance creates two partitions at once and the counts below never match.
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO orders (order_date, customer_id) VALUES "
      "(date_trunc('month', current_date)::date, 1), "
      "(date_trunc('month', current_date)::date + 1, 2)"));
  auto producer_data = ASSERT_RESULT(producer_conn_->FetchAllAsString(select_data));
  ASSERT_EQ(producer_data, "1; 2");
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto consumer_data = ASSERT_RESULT(consumer_conn_->FetchAllAsString(select_data));
  ASSERT_EQ(consumer_data, producer_data);

  // Update the premake so that cron job creates one more partition.
  ASSERT_OK(producer_conn_->Execute("UPDATE partman.part_config SET premake = 2"));
  expected_table_count++;
  ASSERT_NO_FATALS(validate_table_count());

  ASSERT_OK(Switchover());

  // Update premake again after the switchover.
  ASSERT_OK(producer_conn_->Execute("UPDATE partman.part_config SET premake = 3"));
  expected_table_count++;
  ASSERT_NO_FATALS(validate_table_count());

  // Make sure we can drop the extension, but we cannot recreate it while the database is in
  // automatic mode.
  // The cron run_maintenance job can deadlock with the DROP, so retry if it picks us as victim.
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto s = producer_conn_->Execute("DROP EXTENSION pg_partman");
        if (!s.ok() && s.ToString().find("deadlock") != std::string::npos) {
          return false;
        }
        RETURN_NOT_OK(s);
        return true;
      },
      MonoDelta::FromMinutes(2), "Drop pg_partman"));
  ASSERT_NOK_STR_CONTAINS(
      producer_conn_->Execute("CREATE EXTENSION pg_partman WITH SCHEMA partman"),
      "Extension pg_partman is not supported because it contains unsupported DDLs within the "
      "extension script");
}

TEST_F(XClusterDDLReplicationTest, FuncWithDDLsAndDMLs) {
  ASSERT_OK(SetUpClustersAndReplication());

  // create a function which takes a table name as an argument and creates a table with that name
  // and inserts 10 rows into it.
  ASSERT_OK(producer_conn_->Execute(
      R"#(
      CREATE FUNCTION create_and_insert_table(table_name text)
      RETURNS void AS $$ BEGIN
        EXECUTE 'CREATE TABLE ' || quote_ident(table_name) || ' (key int PRIMARY KEY)';
        EXECUTE 'INSERT INTO ' || quote_ident(table_name) || ' VALUES (1), (2), (3), (4), (5), (6),
          (7), (8), (9), (10)';
      END;
      $$ LANGUAGE plpgsql;
      )#"));
  ASSERT_OK(producer_conn_->FetchAllAsString("SELECT create_and_insert_table('test_table');"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"test_table"}));
}

TEST_F(XClusterDDLReplicationTest, AvoidOldCompatibleConsumerSchemaVersion) {
  // Test that we don't use an older consumer schema version if it is at risk of being GC-ed
  // (even if it is compatible).

  // Force us to quickly run out of stored schema versions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_max_old_schema_versions) = 2;

  ASSERT_OK(SetUpClustersAndCheckpointReplicationGroup());
  ASSERT_OK(CreateReplicationFromCheckpoint());

  // Start with an initial schema, we will return to this schema later.
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE tbl1(key int primary key)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO tbl1 SELECT i FROM generate_series(1, 100) as i"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  auto producer_table =
      ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "tbl1"));
  auto stream_id = ASSERT_RESULT(GetCDCStreamID(producer_table.table_id()));

  auto get_stream_entry = [&]() -> Result<cdc::StreamEntryPB> {
    auto producer_map =
        VERIFY_RESULT(GetClusterConfig(consumer_cluster_)).consumer_registry().producer_map();
    auto stream_map = producer_map.at(kReplicationGroupId.ToString()).stream_map();
    return stream_map.at(stream_id.ToString());
  };
  auto get_min_consumer_schema_version =
      [&](const cdc::StreamEntryPB& stream_entry) -> Result<SchemaVersion> {
    auto min_version = stream_entry.schema_versions().current_consumer_schema_version();
    for (const auto& old_version : stream_entry.schema_versions().old_consumer_schema_versions()) {
      min_version = std::min(min_version, old_version);
    }
    return min_version;
  };
  LOG(INFO) << "Original stream entry: " << ASSERT_RESULT(get_stream_entry()).DebugString();

  // Add some columns to increase the schema versions.
  for (int i = 0; i < 4; i++) {
    ASSERT_OK(producer_conn_->Execute(Format("ALTER TABLE tbl1 ADD COLUMN a$0 int", i)));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }
  ASSERT_OK(producer_conn_->Execute(
      Format("INSERT INTO tbl1 SELECT i,i,i FROM generate_series(101, 200) as i")));
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  auto stream_entry_after_adds = ASSERT_RESULT(get_stream_entry());
  LOG(INFO) << "Stream entry after adding columns: " << stream_entry_after_adds.DebugString();
  auto min_consumer_schema_version_after_adds =
      ASSERT_RESULT(get_min_consumer_schema_version(stream_entry_after_adds));

  // Return table to the original schema by dropping columns.
  for (int i = 0; i < 4; i++) {
    ASSERT_OK(producer_conn_->Execute(Format("ALTER TABLE tbl1 DROP COLUMN a$0", i)));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  }
  ASSERT_OK(producer_conn_->Execute(
      Format("INSERT INTO tbl1 SELECT i FROM generate_series(201, 300) as i")));
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"tbl1"}));

  // Table should now have the original schema again, however since that compatible consumer schema
  // version is no longer in the producer->consumer schema map, we should not use the old compatible
  // consumer schema version.

  auto stream_entry_after_drops = ASSERT_RESULT(get_stream_entry());
  LOG(INFO) << "Stream entry after dropping columns: " << stream_entry_after_drops.DebugString();
  auto min_consumer_schema_version_after_drops =
      ASSERT_RESULT(get_min_consumer_schema_version(stream_entry_after_drops));
  LOG(INFO) << "Min schema version after adds: " << min_consumer_schema_version_after_adds
            << ", Min schema version after drops: " << min_consumer_schema_version_after_drops;

  // Verify that the schema version we use for the original schema now is greater than the previous
  // min schema version. Since the min schema version is used for schema GC, using any value lower
  // than a previous min schema version could result in it already having been GC-ed.
  ASSERT_GT(min_consumer_schema_version_after_drops, min_consumer_schema_version_after_adds);
}

TEST_F(XClusterDDLReplicationTest, PublicationDDLsNotReplicated) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE pub_test_table(id int PRIMARY KEY, value TEXT)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE pub_test_table2(id int PRIMARY KEY, data TEXT)"));
  ASSERT_OK(producer_conn_->Execute("CREATE PUBLICATION test_pub FOR TABLE pub_test_table"));
  ASSERT_OK(producer_conn_->Execute("ALTER PUBLICATION test_pub ADD TABLE pub_test_table2"));
  ASSERT_OK(producer_conn_->Execute("DROP PUBLICATION test_pub"));

  // Verify no PUBLICATION entries in ddl_queue.
  auto publication_ddls = ASSERT_RESULT(producer_conn_->FetchRows<std::string>(
      "SELECT yb_data::text FROM yb_xcluster_ddl_replication.ddl_queue "
      "WHERE yb_data->>'command_tag' LIKE '%PUBLICATION%'"));
  ASSERT_TRUE(publication_ddls.empty())
      << "PUBLICATION DDLs should not be replicated. Found: " << AsString(publication_ddls);

  // Verify PUBLICATION DDLs fail on target without manual flag.
  ASSERT_NOK_STR_CONTAINS(
      consumer_conn_->Execute("CREATE PUBLICATION target_test_pub FOR ALL TABLES"),
      "DDL operations are forbidden");

  // Verify PUBLICATION DDLs succeed on target with manual flag.
  ASSERT_OK(consumer_conn_->Execute(
      "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication = true"));
  ASSERT_OK(consumer_conn_->Execute("CREATE PUBLICATION target_test_pub FOR ALL TABLES"));
  ASSERT_OK(consumer_conn_->Execute("DROP PUBLICATION target_test_pub"));
  ASSERT_OK(consumer_conn_->Execute(
      "SET yb_xcluster_ddl_replication.enable_manual_ddl_replication = false"));

  ASSERT_OK(producer_conn_->Execute("DROP TABLE pub_test_table"));
  ASSERT_OK(producer_conn_->Execute("DROP TABLE pub_test_table2"));
}

TEST_F(XClusterDDLReplicationTest, ReplicationSlotCommandsNotReplicated) {
  // Reduce slot inactivity window from default 5mins to 1s to speed up test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cdc_active_replication_slot_window_ms) = 1000;

  ASSERT_OK(SetUpClustersAndReplication());

  // Need replication connection for SLOT commands.
  auto producer_repl_conn =
      ASSERT_RESULT(producer_cluster_.ConnectToDBWithReplication(namespace_name));
  auto consumer_repl_conn =
      ASSERT_RESULT(consumer_cluster_.ConnectToDBWithReplication(namespace_name));

  ASSERT_RESULT(producer_repl_conn.Fetch("CREATE_REPLICATION_SLOT test_slot LOGICAL pgoutput"));

  // Verify ddl_queue is empty since slot commands don't trigger DDL event handlers.
  auto ddl_queue_entries = ASSERT_RESULT(producer_conn_->FetchRows<std::string>(
      "SELECT yb_data::text FROM yb_xcluster_ddl_replication.ddl_queue"));
  ASSERT_TRUE(ddl_queue_entries.empty())
      << "ddl_queue should be empty. Found: " << AsString(ddl_queue_entries);

  // Wait for the slot to become inactive so that we can drop it.
  SleepFor(MonoDelta::FromMilliseconds(FLAGS_ysql_cdc_active_replication_slot_window_ms * 2));
  ASSERT_OK(producer_repl_conn.Execute("DROP_REPLICATION_SLOT test_slot"));

  // Verify SLOT commands succeed on target without manual flag.
  ASSERT_RESULT(
      consumer_repl_conn.Fetch("CREATE_REPLICATION_SLOT consumer_slot LOGICAL pgoutput"));
  SleepFor(MonoDelta::FromMilliseconds(FLAGS_ysql_cdc_active_replication_slot_window_ms * 2));
  ASSERT_OK(consumer_repl_conn.Execute("DROP_REPLICATION_SLOT consumer_slot"));
}

TEST_F(XClusterDDLReplicationTest, DDLQueuePendingBatchErrorSurfacedAfterRestart) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Leave a complete pending DDL batch, then fail while processing it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE test_table_pending_batch (key int PRIMARY KEY);"));
  ASSERT_OK(StringWaiterLogSink("Failing due to xcluster_ddl_queue_handler_fail_at_start")
                .WaitFor(kTimeout));

  auto consumer_ddl_queue_table = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, xcluster::kDDLQueuePgSchemaName,
      xcluster::kDDLQueueTableName));

  auto wait_for_poller_error = [&]() -> Status {
    return WaitFor(
        [&]() -> Result<bool> {
          auto* tserver = consumer_cluster()->mini_tablet_server(0)->server();
          auto* xcluster_consumer = tserver->GetXClusterConsumer();
          if (!xcluster_consumer) {
            return false;
          }
          for (const auto& stat : xcluster_consumer->GetPollerStats()) {
            if (stat.consumer_table_id == consumer_ddl_queue_table.table_id() &&
                !stat.status.ok()) {
              return true;
            }
          }
          return false;
        },
        kTimeout, "Wait for ddl_queue poller to report error in stats");
  };
  ASSERT_OK(wait_for_poller_error());

  // Restart recreates a ddl_queue poller at op_id 0.0, which drains the pending batch via
  // ProcessPendingBatchIfExists before the first GetChanges.
  auto pending_batch_error_waiter = StringWaiterLogSink("Failed to process existing DDL queue");
  ASSERT_OK(consumer_cluster_.mini_cluster_->RestartSync());
  ASSERT_OK(pending_batch_error_waiter.WaitFor(kTimeout));

  ASSERT_OK(wait_for_poller_error());
  // Consumer masters restarted with the tserver, so replication errors start UNINITIALIZED until
  // the poller reports. Without StoreNOKReplicationError this stays UNINITIALIZED.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto admin_out =
            CallAdmin(consumer_cluster(), "get_replication_status", kReplicationGroupId);
        if (!admin_out.ok()) {
          return false;
        }
        return admin_out->find("error: REPLICATION_SYSTEM_ERROR") != std::string::npos;
      },
      kTimeout, "Wait for master to report REPLICATION_SYSTEM_ERROR"));
}

TEST_F(XClusterDDLReplicationTest, DDLQueuePollerPreservesOriginalError) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Cause the target to fail CREATE TABLE DDLs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;

  const auto kTableName = "test_table_fail_create";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int PRIMARY KEY);", kTableName));

  // Wait for DDL replication to pause after hitting the retry limit.
  ASSERT_OK(
      StringWaiterLogSink("DDL replication is paused due to repeated failures").WaitFor(kTimeout));

  auto consumer_ddl_queue_table = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, xcluster::kDDLQueuePgSchemaName,
      xcluster::kDDLQueueTableName));

  auto* tserver = consumer_cluster()->mini_tablet_server(0)->server();
  auto* xcluster_consumer = tserver->GetXClusterConsumer();
  auto pollers_stats = xcluster_consumer->GetPollerStats();
  bool found_ddl_queue_poller = false;
  for (const auto& stat : pollers_stats) {
    if (stat.consumer_table_id == consumer_ddl_queue_table.table_id()) {
      found_ddl_queue_poller = true;
      LOG(INFO) << "DDL queue poller stats: " << stat.status;

      // Verify that the ddl_queue poller's error contains both the pause message and the original
      // error message.
      ASSERT_FALSE(stat.status.ok()) << "Expected ddl_queue poller to have an error status";
      ASSERT_STR_CONTAINS(
          stat.status.ToString(), "DDL replication is paused due to repeated failures");
      ASSERT_STR_CONTAINS(stat.status.ToString(), "Failed DDL operation as requested");
      break;
    }
  }
  ASSERT_TRUE(found_ddl_queue_poller) << "ddl_queue poller not found in TServer xCluster stats";

  // The pause is reported to master as its own replication error, not a generic SYSTEM_ERROR, and
  // carries the handler's error text.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto admin_out =
            CallAdmin(consumer_cluster(), "get_replication_status", kReplicationGroupId);
        if (!admin_out.ok()) {
          return false;
        }
        return admin_out->find("error: REPLICATION_DDL_QUEUE_PAUSED") != std::string::npos &&
               admin_out->find("Failed DDL operation as requested") != std::string::npos;
      },
      kTimeout, "Wait for master to report REPLICATION_DDL_QUEUE_PAUSED"));

  // Check that the master also has the full error string.
  auto& catalog_manager =
      ASSERT_RESULT(consumer_cluster()->GetLeaderMiniMaster())->catalog_manager_impl();
  const auto xcluster_status =
      ASSERT_RESULT(catalog_manager.GetXClusterManagerImpl()->GetXClusterStatus());
  bool found_ddl_queue_status = false;
  for (const auto& group : xcluster_status.inbound_replication_group_statuses) {
    for (const auto& [_, table_statuses] : group.table_statuses_by_namespace) {
      for (const auto& table : table_statuses) {
        if (table.target_table_id == consumer_ddl_queue_table.table_id()) {
          found_ddl_queue_status = true;
          ASSERT_STR_CONTAINS(table.status, "DDL_QUEUE_PAUSED");
          ASSERT_STR_CONTAINS(table.status, "Failed DDL operation as requested");
        }
      }
    }
  }
  ASSERT_TRUE(found_ddl_queue_status) << "ddl_queue table not found in xCluster status";
}

// The ddl_queue poller waits for the other pollers to reach the apply safe time before running a
// DDL batch. This is part of normal replication and must not surface as a replication error.
TEST_F(XClusterDDLReplicationTest, DDLQueueWaitingForSafeTimeIsNotReplicationError) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE lagging_table (key int PRIMARY KEY)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Freeze the pollers of lagging_table so the namespace safe time stops advancing.
  auto lagging_table = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "lagging_table"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(producer_client()->GetTabletsFromTableId(lagging_table.table_id(), 0, &tablets));
  std::unordered_set<TabletId> lagging_tablet_ids;
  std::string filter;
  for (const auto& t : tablets) {
    lagging_tablet_ids.insert(t.tablet_id());
    filter += (filter.empty() ? "" : ",") + t.tablet_id();
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = filter;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(WaitForConsumerPollersToSleep(lagging_tablet_ids));

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE new_table (key int PRIMARY KEY)"));

  auto consumer_ddl_queue_table = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, xcluster::kDDLQueuePgSchemaName,
      xcluster::kDDLQueueTableName));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto* xcluster_consumer =
            consumer_cluster()->mini_tablet_server(0)->server()->GetXClusterConsumer();
        if (!xcluster_consumer) {
          return false;
        }
        for (const auto& stat : xcluster_consumer->GetPollerStats()) {
          if (stat.consumer_table_id == consumer_ddl_queue_table.table_id() &&
              stat.status.IsTryAgain()) {
            return true;
          }
        }
        return false;
      },
      kTimeout, "Wait for ddl_queue poller to wait on the xCluster safe time"));

  // Leave time for the tserver to heartbeat any stored replication error to master.
  SleepFor(3s * kTimeMultiplier);
  auto admin_out =
      ASSERT_RESULT(CallAdmin(consumer_cluster(), "get_replication_status", kReplicationGroupId));
  ASSERT_STR_NOT_CONTAINS(admin_out, "REPLICATION_SYSTEM_ERROR");

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(consumer_conn_->Fetch("SELECT * FROM new_table"));
}

TEST_F(XClusterDDLReplicationTest, VectorIndexCreatedBeforeDrSetup) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  params.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(params));

  ASSERT_OK(producer_conn_->Execute("CREATE EXTENSION vector"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_predr (id serial PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_predr (embedding) VALUES "
      "('[1.0, 2.0, 3.0]'), ('[4.0, 5.0, 6.0]'), ('[7.0, 8.0, 9.0]')"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_predr_idx ON vec_predr USING ybhnsw (embedding vector_l2_ops)"));

  ASSERT_OK(CheckpointReplicationGroupOnNamespaces({namespace_name}));
  ASSERT_OK(BackupFromProducer());
  ASSERT_OK(RestoreToConsumer());
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto c_explain = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF) SELECT id FROM vec_predr "
      "ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 3"));
  ASSERT_STR_CONTAINS(c_explain, "vec_predr_idx");
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_predr (embedding) VALUES ('[0.1, 0.2, 0.3]')"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_predr")), 4);
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_predr")), 4);
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_predr ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 3"));
  auto c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_predr ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 3"));
  ASSERT_EQ(p_search, c_search);
}

class XClusterDDLReplicationVectorIndexParamTest : public XClusterDDLReplicationTest,
                                                 public ::testing::WithParamInterface<bool> {
 protected:
  Status SetUpVectorIndexReplication() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
    auto params = XClusterDDLReplicationTestBase::kDefaultParams;
    params.is_colocated = GetParam();
    RETURN_NOT_OK(SetUpClusters(params));
    RETURN_NOT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
      auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
      return conn.Execute("CREATE EXTENSION vector");
    }));
    RETURN_NOT_OK(
        CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    return CreateReplicationFromCheckpoint();
  }
};

INSTANTIATE_TEST_SUITE_P(
    ColocationMode, XClusterDDLReplicationVectorIndexParamTest, ::testing::Values(false, true));

TEST_P(XClusterDDLReplicationVectorIndexParamTest, VectorIndex) {
  ASSERT_OK(SetUpVectorIndexReplication());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id serial PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test (embedding) VALUES "
      "('[1.0, 2.0, 3.0]'), ('[4.0, 5.0, 6.0]'), ('[7.0, 8.0, 9.0]'), "
      "('[1.5, 2.5, 3.5]'), ('[0.1, 0.2, 0.3]')"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), 5);
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), 5);

  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto c_explain = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF) SELECT id FROM vec_test "
      "ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 5"));
  ASSERT_STR_CONTAINS(c_explain, "vec_test_idx");

  // Vector search after backfill.
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 5"));
  auto c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 5"));
  ASSERT_EQ(p_search, c_search);

  // Vector search after INSERT.
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test (embedding) VALUES ('[0.5, 1.5, 2.5]'), ('[2.0, 3.0, 4.0]')"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 7"));
  c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 7"));
  ASSERT_EQ(p_search, c_search);

  // Vector search after UPDATE.
  ASSERT_OK(producer_conn_->Execute(
      "UPDATE vec_test SET embedding = '[1.1, 2.1, 3.1]' WHERE id = 1"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto p_table = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id, embedding FROM vec_test ORDER BY id"));
  auto c_table = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id, embedding FROM vec_test ORDER BY id"));
  p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 7"));
  c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 7"));
  ASSERT_EQ(p_search, c_search);

  // DELETE.
  ASSERT_OK(producer_conn_->Execute("DELETE FROM vec_test WHERE id = 3"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  auto p_count = ASSERT_RESULT(
      producer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test"));
  auto c_count = ASSERT_RESULT(
      consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test"));
  ASSERT_EQ(p_count, c_count);
  p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 6"));
  c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 6"));
  ASSERT_EQ(p_search, c_search);

  // Drop and recreate index.
  auto p_search_before_drop = p_search;
  ASSERT_OK(producer_conn_->Execute("DROP INDEX vec_test_idx"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 6"));
  c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 6"));
  ASSERT_EQ(p_search, c_search);
  // Recreated index should match pre-drop results.
  ASSERT_EQ(p_search, p_search_before_drop);

  // Insert after recreated index.
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test (embedding) VALUES "
      "('[10, 20, 30]'), ('[40, 50, 60]'), ('[70, 80, 90]'), "
      "('[15, 25, 35]'), ('[55, 65, 75]')"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  p_count = ASSERT_RESULT(
      producer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test"));
  c_count = ASSERT_RESULT(
      consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test"));
  ASSERT_EQ(p_count, c_count);
  p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[50.0, 50.0, 50.0]' LIMIT 11"));
  c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[50.0, 50.0, 50.0]' LIMIT 11"));
  ASSERT_EQ(p_search, c_search);
}

// Renaming a vector index, or moving its table to another schema, must not stall replication.
TEST_P(XClusterDDLReplicationVectorIndexParamTest, AlterVectorIndex) {
  ASSERT_OK(SetUpVectorIndexReplication());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test SELECT g, array_fill(g::real, ARRAY[3])::vector "
      "FROM generate_series(1, 20) g"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto consumer_has_relation = [this](const std::string& name) {
    return consumer_conn_->FetchRow<bool>(Format("SELECT to_regclass('$0') IS NOT NULL", name));
  };

  ASSERT_OK(producer_conn_->Execute("ALTER INDEX vec_test_idx RENAME TO vec_test_idx2"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(consumer_has_relation("public.vec_test_idx2")));

  ASSERT_OK(producer_conn_->Execute("CREATE SCHEMA s"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE vec_test SET SCHEMA s"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(consumer_has_relation("s.vec_test_idx2")));

  // Later table changes and writes still replicate.
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE s.vec_test ADD COLUMN c int"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO s.vec_test SELECT g, array_fill(g::real, ARRAY[3])::vector, g "
      "FROM generate_series(21, 30) g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  constexpr auto kSelectAll = "SELECT id, embedding, c FROM s.vec_test ORDER BY id";
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchAllAsString(kSelectAll)),
      ASSERT_RESULT(consumer_conn_->FetchAllAsString(kSelectAll)));

  // Make sure the table's own schema changes weren't skipped too. Row checks can't tell, since
  // both sides happen to have the same schema versions here. Only non-colocated streams skip.
  if (!GetParam()) {
    auto producer_table = ASSERT_RESULT(GetProducerTable(ASSERT_RESULT(GetYsqlTable(
        &producer_cluster_, namespace_name, "s", "vec_test", /*verify_table_name=*/true,
        /*verify_schema_name=*/true))));
    auto stream_id = ASSERT_RESULT(GetCDCStreamID(producer_table->id()));
    auto cluster_config = ASSERT_RESULT(GetClusterConfig(consumer_cluster_));
    const auto& schema_versions = cluster_config.consumer_registry()
                                      .producer_map()
                                      .at(kReplicationGroupId.ToString())
                                      .stream_map()
                                      .at(stream_id.ToString())
                                      .schema_versions();
    ASSERT_EQ(
        schema_versions.current_producer_schema_version(), producer_table->schema().version());
  }

  // Target search uses the renamed index. No distance ties, so the order is stable.
  constexpr auto kSearch =
      "SELECT id FROM s.vec_test ORDER BY embedding <-> '[25.1, 25.1, 25.1]' LIMIT 5";
  auto c_explain =
      ASSERT_RESULT(consumer_conn_->FetchAllAsString(Format("EXPLAIN (COSTS OFF) $0", kSearch)));
  ASSERT_STR_CONTAINS(c_explain, "vec_test_idx2");
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchAllAsString(kSearch)),
      ASSERT_RESULT(consumer_conn_->FetchAllAsString(kSearch)));
}

// When updating the vector index during apply intent, we skip the row if commit_ht is less than
// the vector index's hybrid_time, to avoid double write since backfill will handle the committed
// intents. However, this is an issue on xCluster target: backfill on target does not see committed
// intents from the source, and commit_ht from the source can be less than the target vector
// index's hybrid_time, so the write can be missing from the vector index. This test verifies
// the fix.
TEST_F(XClusterDDLReplicationTest, VectorIndexLateWriteAfterBackfillMissing) {
  if (!UseYbController()) {
    GTEST_SKIP() << "This test does not work with yb_backup.py";
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.start_yb_controller_servers = true;
  ASSERT_OK(SetUpClusters(params));
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    RETURN_NOT_OK(conn.Execute("CREATE EXTENSION vector"));
    return Status::OK();
  }));
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vector_test (id int PRIMARY KEY, embedding vector(3)) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Block DDL queue so create index runs on producer only.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vector_test_idx ON vector_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_apply_intent) = true;
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vector_test (id, embedding) VALUES (1, '[1.0, 2.0, 3.0]');"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  constexpr auto kIndexStateWait = 30s;
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        return consumer_conn_->FetchRow<bool>(
            "SELECT EXISTS (SELECT 1 FROM pg_index i "
            "JOIN pg_class c ON c.oid = i.indexrelid "
            "WHERE c.relname = 'vector_test_idx' AND i.indisready AND i.indisvalid)");
      },
      kIndexStateWait,
      "consumer vector index backfill"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_apply_intent) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Verify consumer uses the index (LIMIT forces the index path).
  auto c_explain = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF) SELECT id FROM vector_test "
      "ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 1"));
  ASSERT_STR_CONTAINS(c_explain, "vector_test_idx");

  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(
      "SELECT id FROM vector_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 1"));
  auto c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "SELECT id FROM vector_test ORDER BY embedding <-> '[1.0, 2.0, 3.0]' LIMIT 1"));
  ASSERT_EQ(p_search, c_search)
      << "Producer and consumer vector search should match (commit_ht < index ht case).";
}

// Rows of a new colocated table reach the consumer before the DDL queue creates the table there,
// without the reverse mapping entries the table owns. The tablet has to write them once the table
// is created, or search finds none of the rows (GH #34504).
class XClusterDDLReplicationColocatedVectorTest : public XClusterDDLReplicationTest {
 protected:
  static constexpr auto kInsert =
      "INSERT INTO $0 (id, embedding) SELECT id, ('[' || id || ', ' || id * 2 || ', 1]')::vector "
      "FROM generate_series($1, $2) AS g(id)";

  Status SetUpColocatedVectorReplication() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
    auto params = XClusterDDLReplicationTestBase::kDefaultParams;
    params.is_colocated = true;
    RETURN_NOT_OK(SetUpClusters(params));
    RETURN_NOT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
      auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
      return conn.Execute("CREATE EXTENSION vector");
    }));
    RETURN_NOT_OK(
        CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    return CreateReplicationFromCheckpoint();
  }

  // Holds the consumer's DDL queue, so the source's DDLs and rows reach the consumer in that
  // order: the rows first.
  void HoldConsumerDdls() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  }

  Status ReleaseConsumerDdls() {
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
    return Status::OK();
  }

  Status WaitForConsumerIndexReady(const std::string& index_name) {
    return WaitFor(
        [this, &index_name]() -> Result<bool> {
          return consumer_conn_->FetchRow<bool>(Format(
              "SELECT EXISTS (SELECT 1 FROM pg_index i "
              "JOIN pg_class c ON c.oid = i.indexrelid "
              "WHERE c.relname = '$0' AND i.indisready AND i.indisvalid)", index_name));
        },
        kTimeout, Format("consumer vector index $0 ready", index_name));
  }

  void ExpectSameResults(std::initializer_list<std::string> queries) {
    for (const auto& query : queries) {
      auto p_result = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
      auto c_result = ASSERT_RESULT(consumer_conn_->FetchAllAsString(query));
      ASSERT_EQ(p_result, c_result) << query;
    }
  }

  static std::string SearchQuery(const std::string& table, const std::string& vector, int limit) {
    return Format("SELECT id FROM $0 ORDER BY embedding <-> '$1' LIMIT $2", table, vector, limit);
  }
};

TEST_F(XClusterDDLReplicationColocatedVectorTest, RowsBeforeTargetCreateTable) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 50));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 51, 100));
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));

  auto explain = ASSERT_RESULT(consumer_conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF) " + SearchQuery("vec_test", "[1, 2, 1]", 10)));
  ASSERT_STR_CONTAINS(explain, "vec_test_idx");
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), 100);
  // The search wider than the table goes first: with rows the index cannot resolve, it returns
  // none of them, while the narrower searches never finish.
  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[1, 2, 1]", 10),
      SearchQuery("vec_test", "[75, 150, 1]", 10)}));
}

// Rows packed with two schema versions before the consumer's CREATE TABLE, which then installs
// more than one historical packing.
TEST_F(XClusterDDLReplicationColocatedVectorTest, RowsBeforeTargetCreateTableWithAlter) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 50));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE vec_test ADD COLUMN extra int"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 51, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 101, 150));
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));

  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), 150);
  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[25, 50, 1]", 10),
      SearchQuery("vec_test", "[125, 250, 1]", 10),
      "SELECT id, extra FROM vec_test ORDER BY id"}));
}

// The vector column is added by an ALTER before the consumer's CREATE TABLE, so the table is
// created without it and only its old packings have it.
TEST_F(XClusterDDLReplicationColocatedVectorTest, VectorColumnAddedBeforeTargetCreateTable) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE vec_test (id int PRIMARY KEY)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO vec_test SELECT generate_series(1, 20)"));
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE vec_test ADD COLUMN embedding vector(3)"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 21, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));

  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[25, 50, 1]", 10)}));
}

// Rows updated and deleted before the consumer's CREATE TABLE: the repair writes the mappings of
// every version at its own time, so the tombstones of replaced and deleted vectors still win.
TEST_F(XClusterDDLReplicationColocatedVectorTest, UpdatesBeforeTargetCreateTable) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 100));
  // Moves rows 1..20 far away and removes rows 21..30.
  ASSERT_OK(producer_conn_->Execute(
      "UPDATE vec_test SET embedding = ('[' || id * 1000 || ', 0, 0]')::vector WHERE id <= 20"));
  ASSERT_OK(producer_conn_->Execute("DELETE FROM vec_test WHERE id BETWEEN 21 AND 30"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(producer_conn_->Execute(
      "UPDATE vec_test SET embedding = '[-5, -5, -5]' WHERE id = 31"));
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));

  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), 90);
  // The old vectors of rows 1..20 and 31, and the vectors of the deleted rows, are near these
  // query vectors; no row may be returned for them.
  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[1, 2, 1]", 10),
      SearchQuery("vec_test", "[25, 50, 1]", 10)}));
}

// Two tables, each repaired and backfilled on the consumer.
TEST_F(XClusterDDLReplicationColocatedVectorTest, TwoTablesBeforeTargetCreateTable) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  for (const auto* table : {"vec_t0", "vec_t1"}) {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0 (id int PRIMARY KEY, embedding vector(3))", table));
    ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, table, 1, 1000));
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE INDEX $0_idx ON $0 USING ybhnsw (embedding vector_l2_ops)", table));
  }
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  for (const std::string table : {"vec_t0", "vec_t1"}) {
    ASSERT_OK(WaitForConsumerIndexReady(table + "_idx"));
    ASSERT_NO_FATALS(ExpectSameResults({SearchQuery(table, "[0, 0, 0]", 1100)}));
  }
}

// Enough rows before the consumer's CREATE TABLE for the repair to write its entries in several
// batches.
TEST_F(XClusterDDLReplicationColocatedVectorTest, ManyRowsBeforeTargetCreateTable) {
  constexpr int kNumRows = 20000;
  ASSERT_OK(SetUpColocatedVectorReplication());
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, kNumRows));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));

  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(Format(
      "SELECT count(*) FROM ($0) t", SearchQuery("vec_test", "[0, 0, 0]", kNumRows + 100)))),
      kNumRows);
}

// The consumer creates the vector index while the repair of its table is held: the index must not
// be backfilled until the repair is done.
TEST_F(XClusterDDLReplicationColocatedVectorTest, CreateIndexDuringRepair) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_vector_reverse_mapping_repair) = true;
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));

  StringWaiterLogSink held_back("Waiting for the reverse mapping repair of");
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(held_back.WaitFor(kTimeout));
  for (const auto& index : ListVectorIndexes(consumer_cluster())) {
    ASSERT_FALSE(ASSERT_RESULT(index->BackfillDone()));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_vector_reverse_mapping_repair) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));
  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[1, 2, 1]", 10)}));
}

// A failed repair fails the backfill of an index created on the table afterwards, rather than
// holding it back forever.
TEST_F(XClusterDDLReplicationColocatedVectorTest, RepairFailureFailsIndexBackfill) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_vector_reverse_mapping_repair) = true;
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));

  // The replayed CREATE INDEX fails with the repair's error, which the DDL queue logs.
  StringWaiterLogSink create_index_failed(
      "Vector index backfill failed on tablet");
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(create_index_failed.WaitFor(kTimeout));
}

// The consumer tservers restart with the repair pending, which Start relaunches.
TEST_F(XClusterDDLReplicationColocatedVectorTest, RestartDuringRepair) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_vector_reverse_mapping_repair) = true;
  HoldConsumerDdls();
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));

  StringWaiterLogSink held_back("Waiting for the reverse mapping repair of");
  ASSERT_OK(ReleaseConsumerDdls());
  ASSERT_OK(held_back.WaitFor(kTimeout));

  for (size_t i = 0; i != consumer_cluster()->num_tablet_servers(); ++i) {
    ASSERT_OK(consumer_cluster()->mini_tablet_server(i)->Restart());
  }
  consumer_conn_ = std::make_unique<pgwrapper::PGConn>(
      ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name)));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_vector_reverse_mapping_repair) = false;

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));
  ASSERT_NO_FATALS(ExpectSameResults({
      SearchQuery("vec_test", "[0, 0, 0]", 200),
      SearchQuery("vec_test", "[1, 2, 1]", 10)}));
}

// A colocated table whose rows are written after it is created needs no repair.
TEST_F(XClusterDDLReplicationColocatedVectorTest, NoRepairForTableCreatedFirst) {
  ASSERT_OK(SetUpColocatedVectorReplication());
  StringWaiterLogSink repaired("Reverse mapping repair of");
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(producer_conn_->ExecuteFormat(kInsert, "vec_test", 1, 100));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(WaitForConsumerIndexReady("vec_test_idx"));
  ASSERT_FALSE(repaired.IsEventOccurred());
  ASSERT_NO_FATALS(ExpectSameResults({SearchQuery("vec_test", "[0, 0, 0]", 200)}));
}

// A consumer apply inserts its vectors before RocksDB publishes the op's rows and their reverse
// mappings. Until then the chunk holding those vectors must not be saved, since a merge of the
// saved chunk would drop them as deleted. Here the apply is parked right after its insert while
// the vector index is flushed (GH #34246).
TEST_F(XClusterDDLReplicationTest, VectorIndexFlushDuringUnpublishedApply) {
  constexpr int kNumTxns = 4;
  constexpr int kRowsPerTxn = 5;
  constexpr int kNumRows = kNumTxns * kRowsPerTxn;

  const auto producer_tablet_id = ASSERT_RESULT(SetUpSingleTabletVectorIndexTable());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = producer_tablet_id;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(WaitForConsumerPollersToSleep({producer_tablet_id}));

  // Distributed transactions are replicated as external transactions, a single row insert would
  // take the fast path and reach the consumer as a plain write.
  for (int txn = 0; txn != kNumTxns; ++txn) {
    ASSERT_OK(producer_conn_->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    for (int i = 0; i != kRowsPerTxn; ++i) {
      const auto id = txn * kRowsPerTxn + i + 1;
      ASSERT_OK(producer_conn_->ExecuteFormat(
          "INSERT INTO vec_test VALUES ($0, '[$0, $0, $0]')", id));
    }
    ASSERT_OK(producer_conn_->CommitTransaction());
  }

  // The producer applies the committed transactions, inserting their vectors, in the background.
  // Wait for that, so that only the consumer apply inserts vectors once the sync point is armed.
  ASSERT_OK(WaitForAllIntentsApplied(producer_cluster(), kTimeout));
  ASSERT_OK(WaitFor(
      [this] {
        for (const auto& index : ListVectorIndexes(producer_cluster())) {
          if (index->TEST_HasBackgroundInserts()) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Wait for producer vector inserts"));

  CountDownLatch parked(1);
  CountDownLatch resume(1);
  std::atomic<bool> armed{true};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("VectorLSMInsertRegistryBase::ExecuteTasks:Enqueued", [&](void*) {
    if (!armed.exchange(false)) {
      return;
    }
    parked.CountDown();
    resume.Wait();
  });
  sync_point->EnableProcessing();
  auto se = ScopeExit([&resume, sync_point] {
    resume.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_TRUE(parked.WaitFor(kTimeout));

  auto indexes = ListVectorIndexes(consumer_cluster());
  ASSERT_EQ(indexes.size(), 1);
  auto& index = indexes.front();
  ASSERT_OK(index->Flush());
  // A chunk which is not held is saved by the last of its insert tasks.
  ASSERT_OK(WaitFor(
      [&index] { return !index->TEST_HasBackgroundInserts(); }, kTimeout,
      "Wait for vector inserts"));
  ASSERT_NOK(WaitFor(
      [&index] {
        return index->GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue) ==
               storage::FlushAbility::kNoNewData;
      },
      3s * kTimeMultiplier, "Wait for the chunk of the parked apply to be saved"))
      << "The chunk of an unpublished apply was saved";

  resume.CountDown();
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), kNumRows);
  ASSERT_EQ(ASSERT_RESULT(index->TotalEntries()), static_cast<size_t>(kNumRows));
  const auto query = Format(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[0, 0, 0]' LIMIT $0", kNumRows);
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(query)));
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
  auto c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(query));
  ASSERT_EQ(p_search, c_search);
}

// The consumer applies every external transaction of a polled batch in one write op, and that op
// must insert all of its vectors into the vector index at once. A chunk saved with only part of
// them carries the op's OpId as flushed, so neither a restart nor a remote bootstrap from this copy
// replays the op into the index, and the vectors left in later chunks are lost (GH #37821).
TEST_F(XClusterDDLReplicationTest, VectorIndexBootstrapAfterMultiTransactionApply) {
  constexpr int kNumTxns = 4;
  constexpr int kRowsPerTxn = 5;
  constexpr int kNumRows = kNumTxns * kRowsPerTxn;
  // Not a divisor of kNumRows, so a chunk boundary falls inside the transaction applied last, even
  // if the consumer splits the transactions over several ops.
  constexpr size_t kChunkSize = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_initial_chunk_size) = kChunkSize;
  // An op's single insert is not bounded by any chunk or task limit. With one task per vector and
  // a task limit that every consumer op reaches, its insert waits for the index to have no running
  // tasks, as one of vector_index_max_insert_tasks * vector_index_task_size vectors (16k by
  // default) does, on the apply and on the bootstrap replay.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_max_insert_tasks) = kRowsPerTxn;
  const auto producer_tablet_id = ASSERT_RESULT(SetUpSingleTabletVectorIndexTable());

  // Pause replication of the table, so the consumer later receives all transactions in one batch.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = producer_tablet_id;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(WaitForConsumerPollersToSleep({producer_tablet_id}));

  // Distributed transactions are replicated as external transactions, a single row insert would
  // take the fast path and reach the consumer as a plain write.
  for (int txn = 0; txn != kNumTxns; ++txn) {
    ASSERT_OK(producer_conn_->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    for (int i = 0; i != kRowsPerTxn; ++i) {
      const auto id = txn * kRowsPerTxn + i + 1;
      ASSERT_OK(producer_conn_->ExecuteFormat(
          "INSERT INTO vec_test VALUES ($0, '[$0, $0, $0]')", id));
    }
    ASSERT_OK(producer_conn_->CommitTransaction());
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), kNumRows);
  {
    // TotalEntries waits for the running vector inserts.
    auto indexes = ListVectorIndexes(consumer_cluster());
    ASSERT_EQ(indexes.size(), 1);
    ASSERT_EQ(ASSERT_RESULT(indexes.front()->TotalEntries()), static_cast<size_t>(kNumRows));
  }

  // Saved chunks stay, the mutable chunk is lost.
  DisableFlushOnShutdown(*consumer_cluster(), true);
  ASSERT_OK(consumer_cluster()->mini_tablet_server(0)->Restart(
      tserver::WaitTabletsBootstrapped::kTrue));
  auto indexes = ListVectorIndexes(consumer_cluster());
  ASSERT_EQ(indexes.size(), 1);
  ASSERT_EQ(ASSERT_RESULT(indexes.front()->TotalEntries()), static_cast<size_t>(kNumRows));

  auto consumer_conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name));
  const auto query = Format(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[0, 0, 0]' LIMIT $0", kNumRows);
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn.HasIndexScan(query)));
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
  auto c_search = ASSERT_RESULT(consumer_conn.FetchAllAsString(query));
  ASSERT_EQ(p_search, c_search);
}

// The consumer applies a polled batch in one write op, which can write the vectors of applied
// external transactions to the regular DB and the external intents of open ones to the intents DB.
// The intents DB write can stall until the intents DB flushes, and that flush waits for the vector
// indexes to flush. So the op must release the holds on the chunks its vectors went into once the
// regular DB write returned, otherwise a held chunk blocks the vector index flush and the op never
// completes. Here the apply is parked between the two writes, and the vector index flush must
// complete meanwhile (GH #34246).
TEST_F(XClusterDDLReplicationTest, VectorIndexFlushBeforeIntentsWrite) {
  const auto producer_tablet_id = ASSERT_RESULT(SetUpSingleTabletVectorIndexTable());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = producer_tablet_id;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(WaitForConsumerPollersToSleep({producer_tablet_id}));

  // Committed while replication is paused, so the consumer applies it in the same op that writes
  // the intents of the transaction below.
  constexpr int kNumRows = 5;
  ASSERT_OK(producer_conn_->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  for (int id = 1; id <= kNumRows; ++id) {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO vec_test VALUES ($0, '[$0, $0, $0]')", id));
  }
  ASSERT_OK(producer_conn_->CommitTransaction());
  auto open_conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(namespace_name));
  ASSERT_OK(open_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  constexpr int kOpenTxnRowId = kNumRows + 1;
  ASSERT_OK(open_conn.ExecuteFormat(
      "INSERT INTO vec_test VALUES ($0, '[$0, $0, $0]')", kOpenTxnRowId));

  CountDownLatch parked(1);
  CountDownLatch resume(1);
  CountDownLatch flushed(1);
  std::atomic<bool> armed{true};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("Tablet::ApplyKeyValueRowOperations:BeforeIntentsWrite", [&](void*) {
    if (!armed.exchange(false)) {
      return;
    }
    parked.CountDown();
    resume.Wait();
  });
  sync_point->EnableProcessing();
  TestThreadHolder threads;
  // Declared after threads, so a failed assertion releases the parked apply before the flush
  // thread is joined.
  auto release_parked = ScopeExit([&resume, sync_point] {
    resume.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_TRUE(parked.WaitFor(kTimeout));

  auto indexes = ListVectorIndexes(consumer_cluster());
  ASSERT_EQ(indexes.size(), 1);
  auto index = indexes.front();
  // The consumer index was empty before the resume, so this checks that the parked op is the one
  // that inserted the vectors of the committed transaction, i.e. that it holds their chunk.
  ASSERT_EQ(ASSERT_RESULT(index->TotalEntries()), static_cast<size_t>(kNumRows));
  threads.AddThreadFunctor([index, &flushed] {
    ASSERT_OK(index->Flush());
    ASSERT_OK(index->WaitForFlush());
    flushed.CountDown();
  });
  ASSERT_TRUE(flushed.WaitFor(30s * kTimeMultiplier))
      << "Vector index flush is blocked by the apply parked before its intents DB write";

  resume.CountDown();
  threads.WaitAndStop(60s * kTimeMultiplier);
  ASSERT_OK(open_conn.CommitTransaction());
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")),
      kOpenTxnRowId);
  const auto query = Format(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[0, 0, 0]' LIMIT $0", kOpenTxnRowId);
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
  auto c_search = ASSERT_RESULT(consumer_conn_->FetchAllAsString(query));
  ASSERT_EQ(p_search, c_search);
}

// A regular DB flush must not advance the intents DB flushed OpId past vectors that an external
// transaction apply left only in memory (GH #34699).
TEST_F(XClusterDDLReplicationTest, VectorIndexBootstrapAfterRegularFlush) {
  const auto producer_tablet_id = ASSERT_RESULT(SetUpSingleTabletVectorIndexTable());

  // Commit and wait for the producer to apply the transaction while replication is paused, so the
  // consumer gets the intents of the transaction together with its apply and never writes them to
  // the intents DB. CommitTransaction returns before the producer writes the APPLY op. An intents
  // DB write would disable advancing the intents DB flushed OpId for the tablet.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = producer_tablet_id;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(WaitForConsumerPollersToSleep({producer_tablet_id}));

  // A distributed transaction is replicated as an external transaction, a single row insert would
  // take the fast path and reach the consumer as a plain write.
  constexpr int kNumRows = 20;
  ASSERT_OK(producer_conn_->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  for (int id = 1; id <= kNumRows; ++id) {
    ASSERT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO vec_test VALUES ($0, '[$0, $0, $0]')", id));
  }
  ASSERT_OK(producer_conn_->CommitTransaction());
  const auto producer_table = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "vec_test"));
  ASSERT_OK(WaitForTableIntentsApplied(producer_cluster(), producer_table.table_id(), kTimeout));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM vec_test")), kNumRows);

  {
    const auto consumer_table = ASSERT_RESULT(
        GetYsqlTable(&consumer_cluster_, namespace_name, /*schema_name=*/"", "vec_test"));
    auto peers = ListTableActiveTabletPeers(consumer_cluster(), consumer_table.table_id());
    ASSERT_EQ(peers.size(), 1);
    auto consumer_tablet = ASSERT_RESULT(peers.front()->shared_tablet());
    // Fails if the consumer polled the intents without their apply, e.g. split across batches.
    // An intents DB that was never written stays at the initial sequence number.
    ASSERT_EQ(consumer_tablet->intents_db()->GetLatestSequenceNumber(), FLAGS_initial_seqno)
        << "Consumer wrote external intents to its intents DB";

    // TotalEntries waits for the running vector inserts, and the count is the baseline for the
    // check after the restart.
    auto indexes = ListVectorIndexes(consumer_cluster());
    ASSERT_EQ(indexes.size(), 1);
    ASSERT_EQ(ASSERT_RESULT(indexes.front()->TotalEntries()), static_cast<size_t>(kNumRows));

    // The intents DB flushed OpId starts below the vector index one, so the wait below only
    // succeeds if the flush advances it.
    auto state = ASSERT_RESULT(consumer_tablet->GetPersistentState());
    ASSERT_EQ(state.vector_indexes.size(), 1);
    ASSERT_LT(state.intents, state.vector_indexes[0].op_id) << AsString(state);

    ASSERT_OK(consumer_cluster()->FlushTablets(
        tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));
    // The regular DB flush listener advances the intents DB flushed OpId, and may run after the
    // flush returns. It must stop at the vector index flushed OpId.
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      state = VERIFY_RESULT(consumer_tablet->GetPersistentState());
      return state.intents == state.vector_indexes[0].op_id;
    }, 10s * kTimeMultiplier, "Intents DB flushed OpId to match the vector index"));
    ASSERT_LT(state.vector_indexes[0].op_id, state.regular) << AsString(state);
  }

  DisableFlushOnShutdown(*consumer_cluster(), true);
  ASSERT_OK(consumer_cluster()->mini_tablet_server(0)->Restart(
      tserver::WaitTabletsBootstrapped::kTrue));
  auto indexes = ListVectorIndexes(consumer_cluster());
  ASSERT_EQ(indexes.size(), 1);
  ASSERT_EQ(ASSERT_RESULT(indexes.front()->TotalEntries()), static_cast<size_t>(kNumRows));

  auto consumer_conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name));
  const auto query = Format(
      "SELECT id FROM vec_test ORDER BY embedding <-> '[0, 0, 0]' LIMIT $0", kNumRows);
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn.HasIndexScan(query)));
  auto p_search = ASSERT_RESULT(producer_conn_->FetchAllAsString(query));
  auto c_search = ASSERT_RESULT(consumer_conn.FetchAllAsString(query));
  ASSERT_EQ(p_search, c_search);
}

// A DDL that creates a vector index must not commit on the target before backfill completes.
TEST_F(XClusterDDLReplicationTest, VectorIndexReadyBeforeTargetDDLCommits) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
  // So index_build on the target would write the table's reltuples, like with CBO on.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_update_reltuples_after_create_index) = true;
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    return conn.Execute("CREATE EXTENSION vector");
  }));
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, v1 text, embedding vector(3))"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test SELECT g, 'v_' || g, ARRAY[g, g + 1, g + 2]::vector "
      "FROM generate_series(1, 100) AS g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // CREATE INDEX below must keep the target's reltuples, not reset it to 0. The rewrite isn't
  // checked: it resets reltuples to -1 by itself, on the source too.
  ASSERT_OK(consumer_conn_->Execute("ANALYZE vec_test"));
  auto target_reltuples = [this] {
    return consumer_conn_->FetchRow<int64_t>(
        "SELECT reltuples::bigint FROM pg_class WHERE relname = 'vec_test'");
  };
  ASSERT_EQ(ASSERT_RESULT(target_reltuples()), 100);

  const std::string kSearch = "SELECT id FROM vec_test ORDER BY embedding <-> '[1, 2, 3]' LIMIT 5";
  constexpr auto kBackfillSleepSec = 5;

  // Runs ddl on the producer only, then slows the target's vector index backfill and lets the
  // target run ddl, once confirm commit, vector index search should work.
  auto run_ddl_with_slow_target_backfill = [&](const std::string& ddl,
                                               const std::string& is_visible_query) -> Status {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
    RETURN_NOT_OK(producer_conn_->Execute(ddl));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_vector_index_backfill_seconds) =
        kBackfillSleepSec;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          return consumer_conn_->FetchRow<bool>(is_visible_query);
        },
        kTimeout, Format("Commit of $0 on target", ddl)));
    // The index is visible on the target now, so it must serve searches.
    RETURN_NOT_OK(consumer_conn_->Fetch(kSearch));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_vector_index_backfill_seconds) = 0;

    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    auto c_explain =
        VERIFY_RESULT(consumer_conn_->FetchAllAsString("EXPLAIN (COSTS OFF) " + kSearch));
    SCHECK_STR_CONTAINS(c_explain, "vec_test_idx");
    auto p_search = VERIFY_RESULT(producer_conn_->FetchAllAsString(kSearch));
    auto c_search = VERIFY_RESULT(consumer_conn_->FetchAllAsString(kSearch));
    SCHECK_EQ(p_search, c_search, IllegalState, "Producer and consumer searches differ");
    return Status::OK();
  };

  // CREATE INDEX: the target tablets build the vector index on target
  ASSERT_OK(run_ddl_with_slow_target_backfill(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)",
      "SELECT EXISTS (SELECT 1 FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
      "WHERE c.relname = 'vec_test_idx' AND i.indisready AND i.indisvalid)"));
  ASSERT_EQ(ASSERT_RESULT(target_reltuples()), 100);

  // Table rewrite: the target rebuilds the vector index on the new table's tablets.
  ASSERT_OK(run_ddl_with_slow_target_backfill(
      "ALTER TABLE vec_test ALTER COLUMN v1 TYPE varchar(200)",
      "SELECT format_type(atttypid, atttypmod) = 'character varying(200)' FROM pg_attribute "
      "WHERE attrelid = 'vec_test'::regclass AND attname = 'v1'"));
}

// A failed vector index build on the target fails the replayed DDL instead of stalling DDL
// replication, and the retry works once the build can succeed.
TEST_F(XClusterDDLReplicationTest, VectorIndexFailedTargetBuildIsRetried) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
    auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
    return conn.Execute("CREATE EXTENSION vector");
  }));
  ASSERT_OK(CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
  ASSERT_OK(CreateReplicationFromCheckpoint());
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE vec_test (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO vec_test SELECT g, ARRAY[g, g + 1, g + 2]::vector "
      "FROM generate_series(1, 100) AS g"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Build the index on the producer, then fail the target's build.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute(
      "CREATE INDEX vec_test_idx ON vec_test USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
  StringWaiterLogSink replay_failed_log("Vector index backfill failed on tablet");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_vector_index_backfill) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(replay_failed_log.WaitFor(kTimeout));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_vector_index_backfill) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(
      "SELECT EXISTS (SELECT 1 FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
      "WHERE c.relname = 'vec_test_idx' AND i.indisready AND i.indisvalid)")));
}

// #34697: a retried table-rewrite replay on the target can build the ybhnsw index before its
// poller has applied the rewritten table's rows. Those rows arrive as non-transactional writes with
// the source's hybrid time, which is below the index's hybrid time.
class XClusterDDLReplicationRetriedRewriteVectorIndexTest : public XClusterDDLReplicationTest {
 public:
  void TearDown() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) = "";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_disable_delete_old_pollers) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_tablet_deletion) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_vector_index_backfill_seconds) = 0;
    XClusterDDLReplicationTest::TearDown();
  }

 protected:
  static constexpr int kNumRows = 2000;
  static constexpr size_t kSearchLimit = 100;

  Status SetUpTableWithVectorIndex() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
    // The table's rows must arrive after the retry builds the index. With this flag on, the retry
    // waits for its own poller, so they would arrive first.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_safe_time_table_include_stream_id) = false;
    RETURN_NOT_OK(SetUpClusters());
    RETURN_NOT_OK(RunOnBothClusters([this](Cluster* cluster) -> Status {
      auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));
      return conn.Execute("CREATE EXTENSION vector");
    }));
    RETURN_NOT_OK(
        CheckpointReplicationGroup(kReplicationGroupId, /*require_no_bootstrap_needed=*/false));
    RETURN_NOT_OK(CreateReplicationFromCheckpoint());

    RETURN_NOT_OK(producer_conn_->Execute(
        "CREATE TABLE t (id INT PRIMARY KEY, v1 TEXT, embedding vector(3)) SPLIT INTO 1 TABLETS"));
    RETURN_NOT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO t SELECT g, md5(g::text), "
        "('[' || g || ',' || g + 1 || ',' || g + 2 || ']')::vector "
        "FROM generate_series(1, $0) AS g",
        kNumRows));
    RETURN_NOT_OK(producer_conn_->Execute(
        "CREATE INDEX t_l2 ON t USING ybhnsw (embedding vector_l2_ops)"));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());

    RETURN_NOT_OK(consumer_conn_->Execute("SET enable_seqscan = off"));
    consumer_relfilenode_before_ = VERIFY_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
        "SELECT relfilenode FROM pg_class WHERE relname = 't'"));
    return Status::OK();
  }

  // Runs a table rewrite on the source and fails its first replay on the target at commit, after
  // the replay has created the new table and built the index, so that it is rolled back and
  // retried. Returns once the first replay has failed, with the retry's poller held back.
  Status RewriteAndFailFirstReplay() {
    // Keep the first attempt's poller running after its table is rolled back, as seen in #34697.
    // It keeps advancing the safe time of the source tablet, which the retry's poller shares, so
    // the retry's wait for the safe time does not wait for its own poller (#34897).
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_disable_delete_old_pollers) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_tablet_deletion) = true;

    StringWaiterLogSink ddl_failed_log("Failed DDL operation as requested");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) =
        "ALTER TABLE t ALTER COLUMN v1 TYPE";
    RETURN_NOT_OK(producer_conn_->Execute("ALTER TABLE t ALTER COLUMN v1 TYPE VARCHAR(200)"));
    RETURN_NOT_OK(ddl_failed_log.WaitFor(kTimeout));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) = "";
    return Status::OK();
  }

  void ReleaseRetryPoller() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = false;
  }

  Status WaitForRetriedRewrite() {
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          auto relfilenode = VERIFY_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
              "SELECT relfilenode FROM pg_class WHERE relname = 't'"));
          return relfilenode != consumer_relfilenode_before_;
        },
        kTimeout, "Wait for the retried table rewrite to commit on the target"));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_disable_delete_old_pollers) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_tablet_deletion) = false;
    return Status::OK();
  }

  // Checks that a vector search on the target returns the same rows as on the source, after
  // flushing and compacting the target's vector index.
  void VerifyVectorSearch() {
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    const auto table_name = ASSERT_RESULT(GetYsqlTable(
        &consumer_cluster_, namespace_name, /*schema_name=*/"", "t"));
    for (const auto& peer : ListTableActiveTabletPeers(consumer_cluster(), table_name.table_id())) {
      auto tablet = ASSERT_RESULT(peer->shared_tablet());
      auto vector_indexes = tablet->vector_indexes().List();
      ASSERT_TRUE(vector_indexes);
      for (const auto& vector_index : *vector_indexes) {
        ASSERT_OK(vector_index->Flush());
        ASSERT_OK(vector_index->WaitForFlush());
        ASSERT_OK(vector_index->Compact());
        ASSERT_OK(vector_index->WaitForCompaction());
      }
    }

    ASSERT_EQ(
        ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM t")), kNumRows);
    const auto search_query =
        Format("SELECT id FROM t ORDER BY embedding <-> '[1, 2, 3]' LIMIT $0", kSearchLimit);
    ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->HasIndexScan(search_query)));
    auto p_search = ASSERT_RESULT(producer_conn_->FetchRows<int32_t>(search_query));
    auto c_search = ASSERT_RESULT(consumer_conn_->FetchRows<int32_t>(search_query));
    ASSERT_EQ(p_search.size(), kSearchLimit);
    ASSERT_EQ(p_search, c_search);
  }

  Oid consumer_relfilenode_before_ = 0;
};

// The retry builds the index on the empty table, and the rows are applied afterwards.
TEST_F(XClusterDDLReplicationRetriedRewriteVectorIndexTest, RowsAppliedAfterBackfill) {
  ASSERT_OK(SetUpTableWithVectorIndex());
  ASSERT_OK(RewriteAndFailFirstReplay());
  ASSERT_OK(WaitForRetriedRewrite());
  ReleaseRetryPoller();
  ASSERT_NO_FATALS(VerifyVectorSearch());
}

// The rows are applied after the retry has added the index to the tablet but before its backfill
// reads the table, so both the apply and the backfill insert them into the index. The default
// hnswlib backend tolerates the repeated vector ids; usearch does not (#34921). Search must not
// return the rows twice.
TEST_F(XClusterDDLReplicationRetriedRewriteVectorIndexTest, RowsAppliedBeforeBackfillRead) {
  ASSERT_OK(SetUpTableWithVectorIndex());
  // Set before the rewrite so that the retry's backfill cannot start without the delay. The first
  // replay's backfill is delayed too, so each log line below is expected once per replay.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_vector_index_backfill_seconds) =
      15 * kTimeMultiplier;
  StringWaiterLogSink backfill_started_log("Backfill: vector_index:");
  StringWaiterLogSink backfill_done_log(Format(": $0 entries in ", kNumRows));
  auto wait_for_both_replays = [](StringWaiterLogSink& log, const std::string& description) {
    return WaitFor(
        [&log] { return log.GetEventCount() >= 2; }, kTimeout,
        Format("Wait for both replays: $0", description));
  };
  ASSERT_OK(RewriteAndFailFirstReplay());

  ASSERT_OK(wait_for_both_replays(backfill_started_log, "backfill started"));
  ReleaseRetryPoller();
  // Backfilling all the rows confirms they were applied before the retry's backfill read the table.
  ASSERT_OK(wait_for_both_replays(backfill_done_log, "backfill done with all the rows"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_vector_index_backfill_seconds) = 0;

  ASSERT_OK(WaitForRetriedRewrite());
  ASSERT_NO_FATALS(VerifyVectorSearch());
}

// The rows applied after the backfill are not flushed to the index before an ungraceful restart.
// Bootstrap must replay them into the index, although their hybrid time is below its own.
TEST_F(XClusterDDLReplicationRetriedRewriteVectorIndexTest, RowsAppliedAfterBackfillBootstrap) {
  ASSERT_OK(SetUpTableWithVectorIndex());
  ASSERT_OK(RewriteAndFailFirstReplay());
  ASSERT_OK(WaitForRetriedRewrite());
  ReleaseRetryPoller();
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_OK(consumer_cluster()->FlushTablets(
      tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));
  const auto table_name = ASSERT_RESULT(GetYsqlTable(
      &consumer_cluster_, namespace_name, /*schema_name=*/"", "t"));
  for (const auto& peer : ListTableActiveTabletPeers(consumer_cluster(), table_name.table_id())) {
    auto state = ASSERT_RESULT(ASSERT_RESULT(peer->shared_tablet())->GetPersistentState());
    ASSERT_EQ(state.vector_indexes.size(), 1);
    ASSERT_LT(state.vector_indexes[0].op_id.index, state.regular.index) << AsString(state);
  }

  DisableFlushOnShutdown(*consumer_cluster(), true);
  for (size_t i = 0; i != consumer_cluster()->num_tablet_servers(); ++i) {
    ASSERT_OK(consumer_cluster()->mini_tablet_server(i)->Restart());
  }
  consumer_conn_ = std::make_unique<pgwrapper::PGConn>(
      ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name)));
  ASSERT_OK(consumer_conn_->Execute("SET enable_seqscan = off"));
  ASSERT_NO_FATALS(VerifyVectorSearch());
}

// A replayed DDL that creates a table waits for the xCluster safe time, so the table's rows are
// applied before it commits. When the replay is retried, the first attempt's poller can still be
// running. The retry must wait for its own poller.
class XClusterDDLReplicationRetriedRewriteSafeTimeTest : public XClusterDDLReplicationTest {
 public:
  void TearDown() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) = "";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_disable_delete_old_pollers) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_tablet_deletion) = false;
    XClusterDDLReplicationTest::TearDown();
  }

 protected:
  static constexpr int kNumRows = 100;
};

TEST_F(XClusterDDLReplicationRetriedRewriteSafeTimeTest, RetryWaitsForItsOwnPoller) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(
      producer_conn_->Execute("CREATE TABLE t (id INT PRIMARY KEY, v1 TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO t SELECT g, md5(g::text) FROM generate_series(1, $0) AS g", kNumRows));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM t")), kNumRows);

  const auto relfilenode_before = ASSERT_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
      "SELECT relfilenode FROM pg_class WHERE relname = 't'"));

  // Keep the first attempt's poller and its target tablet alive. In practice the poller lingers
  // after the failure, still publishing safe times for the same source tablet.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_disable_delete_old_pollers) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_tablet_deletion) = true;

  StringWaiterLogSink ddl_failed_log("Failed DDL operation as requested");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) =
      "ALTER TABLE t ALTER COLUMN v1 TYPE";
  ASSERT_OK(producer_conn_->Execute("ALTER TABLE t ALTER COLUMN v1 TYPE VARCHAR(200)"));
  ASSERT_OK(ddl_failed_log.WaitFor(kTimeout));

  // Hold back the retry's poller. This blocks only pollers that have not polled yet, so the first
  // attempt's poller keeps running.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) = "";

  auto relfilenode_changed = [&]() -> Result<bool> {
    auto relfilenode = VERIFY_RESULT(consumer_conn_->FetchRow<pgwrapper::PGOid>(
        "SELECT relfilenode FROM pg_class WHERE relname = 't'"));
    return relfilenode != relfilenode_before;
  };
  SleepFor(20s * kTimeMultiplier);
  ASSERT_FALSE(ASSERT_RESULT(relfilenode_changed()))
      << "The retried rewrite committed while its poller was held back";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = false;
  ASSERT_OK(WaitFor(
      relfilenode_changed, kTimeout, "Wait for the retried table rewrite to commit on the target"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT count(*) FROM t")), kNumRows);
}

TEST_F(XClusterDDLReplicationTest, CloneSourceDatabaseIncludesDDLReplicationTables) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(EnablePITROnClusters());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE t1(k int PRIMARY KEY, v int)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO t1 VALUES (1, 100)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto consumer_row =
      ASSERT_RESULT((consumer_conn_->FetchRow<int32_t, int32_t>("SELECT k, v FROM t1")));
  ASSERT_EQ(consumer_row, (std::make_tuple(1, 100)));

  ASSERT_OK(producer_conn_->Execute("ALTER TABLE t1 ADD COLUMN v2 text"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto consumer_col_count = ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(
      "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 't1'"));
  ASSERT_EQ(consumer_col_count, 3);

  auto source_schema_count = ASSERT_RESULT(
      producer_conn_->FetchRow<int64_t>("SELECT COUNT(*) FROM information_schema.schemata "
                                        "WHERE schema_name = 'yb_xcluster_ddl_replication'"));
  ASSERT_EQ(source_schema_count, 1);

  const auto clone_db_name = namespace_name + "_clone";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", clone_db_name, namespace_name));

  auto clone_conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(clone_db_name));

  auto clone_row = ASSERT_RESULT((clone_conn.FetchRow<int32_t, int32_t>("SELECT k, v FROM t1")));
  ASSERT_EQ(clone_row, (std::make_tuple(1, 100)));

  auto clone_col_count = ASSERT_RESULT(clone_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 't1'"));
  ASSERT_EQ(clone_col_count, 3);

  auto clone_schema_count = ASSERT_RESULT(
      clone_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM information_schema.schemata "
                                   "WHERE schema_name = 'yb_xcluster_ddl_replication'"));
  ASSERT_EQ(clone_schema_count, 1);

  for (const auto& table_name : {xcluster::kDDLQueueTableName, xcluster::kDDLReplicatedTableName}) {
    auto result = GetYsqlTable(
        &producer_cluster_, clone_db_name, xcluster::kDDLQueuePgSchemaName, table_name);
    ASSERT_TRUE(result.ok()) << "Table " << table_name
                             << " should exist in the clone: " << result.status();
  }

  // YBCGetXClusterRole returns NOT_AUTOMATIC_MODE for the cloned db since it is not part of any
  // xCluster replication group, so the extension should not capture DDLs.
  auto clone_role = ASSERT_RESULT(clone_conn.FetchRowAsString(
      "SELECT yb_xcluster_ddl_replication.get_replication_role()"));
  ASSERT_EQ(clone_role, "not_automatic_mode");

  auto ddl_queue_count_before = ASSERT_RESULT(clone_conn.FetchRow<int64_t>(
      "SELECT count(*) FROM yb_xcluster_ddl_replication.ddl_queue"));
  ASSERT_OK(clone_conn.Execute("CREATE TABLE t2(k int PRIMARY KEY)"));
  auto ddl_queue_count_after = ASSERT_RESULT(clone_conn.FetchRow<int64_t>(
      "SELECT count(*) FROM yb_xcluster_ddl_replication.ddl_queue"));
  ASSERT_EQ(ddl_queue_count_before, ddl_queue_count_after)
      << "Extension should not capture new DDLs in cloned db";
}

// CREATE, RENAME, CREATE on the same relation name in one source transaction. The handler must
// scope per-DDL source-table mappings so that the second CREATE doesn't collide with the first.
TEST_F(XClusterTransactionalDDLReplicationTest, TransactionalDDLPerDDLRelationMappingScoping) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "CREATE TABLE foo (key INT PRIMARY KEY); "
      "ALTER TABLE foo RENAME TO bar; "
      "CREATE TABLE foo (key INT PRIMARY KEY); "
      "COMMIT"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"foo", "bar"})), 2);
}

// Accumulate transactional DDLs while the handler is blocked partway through the batch, then step
// down the DDL queue tablet leader. The new leader should retry the batch from scratch and apply
// it atomically.
TEST_F(XClusterTransactionalDDLReplicationTest, TransactionalDDLWithStepdown) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE step_table (key int PRIMARY KEY);"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Block inside the handler after 2 DDLs have run in the open transaction. The pending COMMIT
  // will be rolled back by the stepdown and the new leader should retry the batch from scratch.
  std::atomic<int> ddl_processed_count{0};
  auto& sync_point = *SyncPoint::GetInstance();
  auto sync_point_cleanup = ScopeExit([&sync_point] {
    sync_point.DisableProcessing();
    sync_point.ClearAllCallBacks();
  });
  sync_point.SetCallBack(
      "XClusterDDLQueueHandler::DDLQueryProcessed",
      [&ddl_processed_count](void*) {
        const int count = ddl_processed_count.fetch_add(1) + 1;
        if (count == 2) {
          TEST_SYNC_POINT("TransactionalDDLWithStepdown::SecondDDLProcessed");
        }
      });
  sync_point.LoadDependency(
      {{.predecessor = "TransactionalDDLWithStepdown::Continue",
        .successor = "TransactionalDDLWithStepdown::SecondDDLProcessed"}});
  sync_point.EnableProcessing();

  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "ALTER TABLE step_table ADD COLUMN a int; "
      "ALTER TABLE step_table ADD COLUMN b text; "
      "ALTER TABLE step_table RENAME COLUMN a TO val; "
      "ALTER TABLE step_table DROP COLUMN b; "
      "COMMIT"));

  // DDL queue entries replicate but the handler is blocked partway through the batch.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());
  ASSERT_OK(LoggedWaitFor(
      [&] { return ddl_processed_count.load() >= 2; }, kTimeout,
      "Wait for handler to execute 2 DDLs of batch"));

  ASSERT_OK(StepDownDdlQueueTablet(producer_cluster_));
  ASSERT_OK(StepDownDdlQueueTablet(consumer_cluster_));

  // Release the old leader. The new leader should replay the batch from DDL 1.
  TEST_SYNC_POINT("TransactionalDDLWithStepdown::Continue");
  sync_point.DisableProcessing();
  sync_point.ClearAllCallBacks();

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Final column set: key, val (a renamed to val, b dropped).
  auto col_count = ASSERT_RESULT(CountConsumerTableColumns({"step_table"}));
  ASSERT_EQ(col_count, 2);
}

// A mid-batch DDL failure inside a transactional batch should retry cleanly and succeed once the
// injected failure clears. Cover both target-side and source-side failure injection.
TEST_F(XClusterTransactionalDDLReplicationTest,
       TransactionalDDLBatchAtomicityOnMidBatchFailure) {
  ASSERT_OK(SetUpClustersAndReplication());
  auto fail_ddl_cleanup = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  });

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE drop_atomic_a (key INT PRIMARY KEY)"));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE drop_atomic_b (key INT PRIMARY KEY)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Source-side failure: the source DDL fails before commit, so nothing should replicate and
  // both tables should still exist on the target.
  ASSERT_OK(producer_conn_->Execute("SET yb_test_fail_next_ddl=1"));
  ASSERT_NOK(producer_conn_->Execute(
      "BEGIN; "
      "DROP TABLE drop_atomic_a; "
      "DROP TABLE drop_atomic_b; "
      "COMMIT"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"drop_atomic_a", "drop_atomic_b"})), 2);

  // Target-side failure: source commits successfully but the target keeps aborting the batch
  // until we lift the failure injection.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "DROP TABLE drop_atomic_a; "
      "DROP TABLE drop_atomic_b; "
      "COMMIT"));

  // Wait for two failed attempts to confirm the handler is retrying the full batch.
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  // Both tables should still exist on the target since each failed batch attempt was rolled back.
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"drop_atomic_a", "drop_atomic_b"})), 2);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"drop_atomic_a", "drop_atomic_b"})), 0);
}

// While the handler is paused mid-batch inside an open PG transaction, the partial DDLs and DMLs
// from the source transaction must not be visible to a fresh connection on the target.
TEST_F(XClusterTransactionalDDLReplicationTest, TransactionalDDLBatchMidBatchVisibility) {
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE mid_batch_test (key INT PRIMARY KEY, col1 INT)"));
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE mid_batch_dml_only (key INT PRIMARY KEY, col1 INT)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Block after the first DDL until the test triggers Continue. The callback bumps a counter so
  // the test can wait for DDL 1 to finish without sleeping.
  std::atomic<int> ddl_processed_count{0};
  auto& sync_point = *SyncPoint::GetInstance();
  auto sync_point_cleanup = ScopeExit([&sync_point] {
    sync_point.DisableProcessing();
    sync_point.ClearAllCallBacks();
  });
  sync_point.SetCallBack(
      "XClusterDDLQueueHandler::DDLQueryProcessed",
      [&ddl_processed_count](void*) { ddl_processed_count.fetch_add(1); });
  sync_point.LoadDependency(
      {{.predecessor = "TransactionalDDLBatchMidBatchVisibility::Continue",
        .successor = "XClusterDDLQueueHandler::DDLQueryProcessed"}});
  sync_point.EnableProcessing();

  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "INSERT INTO mid_batch_dml_only (key, col1) VALUES (1, 100); "
      "INSERT INTO mid_batch_test (key, col1) VALUES (1, 100); "
      "ALTER TABLE mid_batch_test RENAME TO mid_batch_renamed; "
      "ALTER TABLE mid_batch_renamed ADD COLUMN col2 INT; "
      "COMMIT"));

  // Wait for the handler to execute DDL 1 (RENAME) and block on the sync point.
  ASSERT_OK(LoggedWaitFor(
      [&] { return ddl_processed_count.load() >= 1; }, kTimeout,
      "Wait for handler to execute DDL 1 of batch"));

  // The rename ran inside an uncommitted PG transaction, so it must be invisible from outside.
  // The DML also belongs to the unfinished batch and should not yet be visible.
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"mid_batch_test"})), 1);
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"mid_batch_renamed"})), 0);
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(
          "SELECT COUNT(*) FROM mid_batch_dml_only WHERE key = 1")),
      0);

  // Release the handler to execute DDL 2 and COMMIT.
  TEST_SYNC_POINT("TransactionalDDLBatchMidBatchVisibility::Continue");
  sync_point.DisableProcessing();
  sync_point.ClearAllCallBacks();

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"mid_batch_test"})), 0);
  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"mid_batch_renamed"})), 1);

  // key + col1 + col2.
  auto col_count = ASSERT_RESULT(CountConsumerTableColumns({"mid_batch_renamed"}));
  ASSERT_EQ(col_count, 3);

  // The DML from the source transaction is now visible on the (renamed) target table.
  auto row = ASSERT_RESULT((consumer_conn_->FetchRow<int32_t, int32_t, std::optional<int32_t>>(
      "SELECT key, col1, col2 FROM mid_batch_renamed WHERE key = 1")));
  ASSERT_EQ(row, std::make_tuple(1, 100, std::optional<int32_t>{}));
  auto dml_only_row = ASSERT_RESULT((consumer_conn_->FetchRow<int32_t, int32_t>(
      "SELECT key, col1 FROM mid_batch_dml_only WHERE key = 1")));
  ASSERT_EQ(dml_only_row, std::make_tuple(1, 100));
}

// On abort, preserve colocation metadata so retry-created tables keep replicating DML.
TEST_F(XClusterTransactionalDDLReplicationTest, ColocatedBatchRetryPreservesMetadata) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));

  // Force initial target-side attempts to fail. Bump retry limit so we don't pause replication.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "CREATE TABLE coloc_t1 (key INT PRIMARY KEY, val INT); "
      "CREATE TABLE coloc_t2 (key INT PRIMARY KEY, val INT); "
      "ALTER TABLE coloc_t1 ADD COLUMN extra INT; "
      "ALTER TABLE coloc_t2 ADD COLUMN extra INT; "
      "COMMIT"));

  // Ensure the colocated tablet has processed all the change metadata ops for these DDLs even
  // though the DDL queue handler is currently paused on failure injection.
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Wait for the batch to fail at least twice so we exercise the abort path.
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  // Allow the next retry to succeed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  ASSERT_EQ(ASSERT_RESULT(CountConsumerTables({"coloc_t1", "coloc_t2"})), 2);
  for (const auto& table_name : {"coloc_t1", "coloc_t2"}) {
    ASSERT_EQ(ASSERT_RESULT(CountConsumerTableColumns({table_name})), 3)
        << "Unexpected column count for " << table_name;
  }

  // DML on the recovered tables should replicate, proving the retry preserved enough metadata to
  // hook up the new tables to the existing colocation tablet's replication stream.
  ASSERT_OK(producer_conn_->Execute("INSERT INTO coloc_t1 VALUES (1, 10, 100)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO coloc_t2 VALUES (2, 20, 200)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  auto t1_row = ASSERT_RESULT((consumer_conn_->FetchRow<int32_t, int32_t, int32_t>(
      "SELECT key, val, extra FROM coloc_t1 WHERE key = 1")));
  ASSERT_EQ(t1_row, (std::make_tuple(1, 10, 100)));

  auto t2_row = ASSERT_RESULT((consumer_conn_->FetchRow<int32_t, int32_t, int32_t>(
      "SELECT key, val, extra FROM coloc_t2 WHERE key = 2")));
  ASSERT_EQ(t2_row, (std::make_tuple(2, 20, 200)));
}

// The ddl_queue handler caches its PG connection. If the target's Postgres restarts (eg. nemesis
// in a stress test), that cached connection becomes invalid. Verify that the handler reconnects
// on its next retry instead of looping forever on the dead connection.
TEST_F(XClusterDDLReplicationTest, ReconnectAfterTargetPostgresRestart) {
  // Disable the handler advisory lock for this test. After a PG restart the old session's
  // advisory lock lingers until its lease expires, which is a separate concern from the connection
  // reconnect behaviour under test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_advisory_lock_key) = 0;
  ASSERT_OK(SetUpClustersAndReplication());

  ASSERT_OK(producer_conn_->Execute("CREATE TABLE test_table (key int primary key)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Restart Postgres on the target, invalidating the handler's cached connection.
  ASSERT_OK(consumer_cluster_.mini_cluster_->mini_tablet_server(consumer_cluster_.pg_ts_idx_)
                ->server()
                ->RestartPG());

  ASSERT_OK(producer_conn_->Execute("ALTER TABLE test_table ADD COLUMN a int"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO test_table VALUES (1, 10)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{"test_table"}));
}

// ADD CONSTRAINT ... FOREIGN KEY must not re-validate existing rows. child and parent
// replicate on independent pollers, so a child row can arrive before the parent
// row it references, and validation would fail.
TEST_F(XClusterDDLReplicationTest, AddForeignKeySkipsValidationOnTarget) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE parent (id int PRIMARY KEY)"));
  ASSERT_OK(producer_conn_->Execute("CREATE TABLE child (key int PRIMARY KEY, fk_col int)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Pause the DDL handler, and later unpause so that ADD CONSTRAINT is validated only
  // after the child (not the parent) row has replicated.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(producer_conn_->Execute(
      "ALTER TABLE child ADD CONSTRAINT child_fk FOREIGN KEY (fk_col) REFERENCES parent (id)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNowWithoutDDLQueue());

  // Freeze the parent tablets so its incoming row does not replicate, while the child does.
  auto parent_table =
      ASSERT_RESULT(GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", "parent"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(producer_client()->GetTabletsFromTableId(parent_table.table_id(), 0, &tablets));
  std::unordered_set<TabletId> parent_tablet_ids;
  std::string filter;
  for (const auto& t : tablets) {
    parent_tablet_ids.insert(t.tablet_id());
    filter += (filter.empty() ? "" : ",") + t.tablet_id();
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = filter;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;

  // Wait until the parent-tablet pollers are sleeping on the filter, so no in-flight GetChanges can
  // still fetch the parent row inserted below.
  ASSERT_OK(WaitForConsumerPollersToSleep(parent_tablet_ids));

  ASSERT_OK(producer_conn_->Execute("INSERT INTO parent VALUES (6)"));
  ASSERT_OK(producer_conn_->Execute("INSERT INTO child VALUES (1, 6)"));
  ASSERT_OK(consumer_conn_->Execute("SET yb_xcluster_consistency_level = tablet"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(consumer_conn_->FetchRow<int64_t>(
                   "SELECT COUNT(*) FROM child WHERE fk_col = 6")) == 1;
      },
      kTimeout, "child row replicated"));

  // Resume the ddl queue handler, verify that target skips fk validation. Otherwise target
  // DDL would fail due to validation failure.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(consumer_conn_->FetchRow<int64_t>(
                   "SELECT COUNT(*) FROM pg_constraint WHERE conname = 'child_fk'")) == 1;
      },
      kTimeout, "constraint created on target"));

  // Unfreeze and confirm the lagging parent row catch up.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int32_t>("SELECT id FROM parent WHERE id = 6")), 6);
}

// Regression for the SchedulePostTabletCreationTasks check-then-act race. Concurrent heartbeat
// threads can each schedule AddTableToXClusterTargetTask for the same multi-tablet table, and
// the duplicates fail with "N:1 replication topology not supported", aborting the target CREATE.
TEST_F(XClusterDDLReplicationTest, CreateMultiTabletTableDoesNotScheduleDuplicateTasks) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.replication_factor = 3;
  ASSERT_OK(SetUpClustersAndReplication(params));
  ASSERT_OK(MoveDdlQueueTabletLeaderToPgProxy(consumer_cluster_));

  // The normal check-then-act window is tiny, so we widen it with a delay to make the real
  // concurrent heartbeat race reproduce reliably.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_at_start_of_schedule_post_tablet_create_tasks_ms) =
      3000;

  StringWaiterLogSink n1_error_sink("N:1 replication topology not supported");

  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE many_tablets (key int PRIMARY KEY) SPLIT INTO 16 TABLETS;"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        SCHECK(
            !n1_error_sink.IsEventOccurred(), IllegalState,
            "Duplicate AddTableToXClusterTargetTask scheduled for the target table: hit 'N:1 "
            "replication topology not supported'.");
        return VERIFY_RESULT(CountConsumerTables({"many_tablets"})) == 1;
      },
      180s * kTimeMultiplier, "CREATE TABLE replicates to target"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
}

// Tests for replicating index backfill writes from the source instead of rerunning the backfill
// locally on the target, gated by the xcluster_use_target_applied_filter autoflag
class XClusterDDLReplicationIndexBackfillTest : public XClusterDDLReplicationTest {
 protected:
  static constexpr auto kTableName = "idx_backfill_src";
  static constexpr auto kIndexName = "idx_backfill_src_idx";
  static constexpr auto kIndexName2 = "idx_backfill_src_idx2";
  static constexpr auto kCol = "val";
  static constexpr int kNumRows = 500;

  Status CreateBaseTable() {
    RETURN_NOT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0(key int PRIMARY KEY, $1 int)", kTableName, kCol));
    RETURN_NOT_OK(producer_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i % 7 FROM generate_series(1, $1) AS i", kTableName, kNumRows));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    return VerifyWrittenRecords(std::vector<TableName>{kTableName});
  }

  // Verifies the new filter bit set on the index table's stream, both on the source
  // SysCDCStreamEntryPB and mirrored onto the target's consumer registry cdc::StreamEntryPB.
  void VerifyFilterTargetAppliedBit(bool expected, const std::string& index_name = kIndexName) {
    auto producer_table = ASSERT_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", index_name));
    master::ListCDCStreamsResponsePB stream_resp;
    ASSERT_OK(GetCDCStreamForTable(producer_table.table_id(), &stream_resp));
    ASSERT_EQ(stream_resp.streams_size(), 1);
    EXPECT_EQ(stream_resp.streams(0).xcluster_use_target_applied_filter(), expected);

    auto stream_id = ASSERT_RESULT(GetCDCStreamID(producer_table.table_id()));
    auto producer_map = ASSERT_RESULT(GetClusterConfig(consumer_cluster_))
                            .consumer_registry().producer_map();
    ASSERT_TRUE(ContainsKey(producer_map, kReplicationGroupId.ToString()));
    const auto& stream_map = producer_map.at(kReplicationGroupId.ToString()).stream_map();
    ASSERT_TRUE(ContainsKey(stream_map, stream_id.ToString()));
    EXPECT_EQ(stream_map.at(stream_id.ToString()).xcluster_use_target_applied_filter(), expected);
  }

  std::string IndexCountStmt(const std::string& index_name = kIndexName) const {
    return Format(
        "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 >= 0", index_name, kTableName, kCol);
  }

  void VerifyIndex(const std::string& description, const std::string& index_name = kIndexName) {
    const auto index_count_stmt = IndexCountStmt(index_name);
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return consumer_conn_->HasIndexScan(index_count_stmt); },
        kTimeout, description));
    ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(index_count_stmt)), kNumRows);
    ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
  }

  // Runs an UPDATE inside the source's index backfill window, so the source writes an index
  // tombstone at a time after the backfill read time. The target must end up with no index entry
  // for the pre-UPDATE value.
  void TestConcurrentUpdateDuringBackfill(bool colocated) {
    auto params = XClusterDDLReplicationTestBase::kDefaultParams;
    params.is_colocated = colocated;
    ASSERT_OK(SetUpClustersAndReplication(params));
    ASSERT_OK(CreateBaseTable());

    // One sleep at the top of BackfillIndexesForYsql, so this is the whole window for the UPDATE.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_slowdown_backfill_by_ms) = 3000 * kTimeMultiplier;
    StringWaiterLogSink target_deferred_log("Skipping local index backfill for indexed_table");
    // Logged before the slowdown sleep, so the read time is already chosen when this fires.
    StringWaiterLogSink backfill_started_log("Begin BackfillIndexesForYsql");

    TestThreadHolder thread_holder;
    thread_holder.AddThreadFunctor([this]() {
      auto conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(namespace_name));
      ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1($2 ASC)", kIndexName, kTableName, kCol));
    });
    ASSERT_OK(backfill_started_log.WaitFor(kTimeout));
    ASSERT_OK(producer_conn_->ExecuteFormat("UPDATE $0 SET $1 = -$1", kTableName, kCol));

    thread_holder.JoinAll();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_slowdown_backfill_by_ms) = 0;
    ASSERT_OK(target_deferred_log.WaitFor(kTimeout));

    // Every value is negative now, so an index scan of the positive range must return nothing, and
    // each cluster's index must agree with its own base table.
    const auto scan_stmt = Format(
        "/*+ IndexScan($0) */ SELECT COUNT(*) FROM $1 WHERE $2 > 0", kIndexName, kTableName, kCol);
    const auto index_check =
        Format("SELECT COUNT(*) FROM yb_index_check('$0'::regclass)", kIndexName);
    ASSERT_OK(producer_conn_->Execute("SET enable_seqscan = off"));
    ASSERT_OK(consumer_conn_->Execute("SET enable_seqscan = off"));
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return consumer_conn_->HasIndexScan(scan_stmt); }, kTimeout,
        "Replicated backfill index ready on consumer"));
    ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
    ASSERT_EQ(ASSERT_RESULT(producer_conn_->FetchRow<int64_t>(scan_stmt)), 0);
    ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(scan_stmt)), 0);
    ASSERT_EQ(ASSERT_RESULT(producer_conn_->FetchRow<int64_t>(index_check)), 0);
    ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(index_check)), 0);
  }

  Result<ColocationId> GetSourceColocationId(const std::string& table_name) {
    auto table = VERIFY_RESULT(GetProducerTable(VERIFY_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", table_name))));
    return table->schema().colocation_id();
  }

  Result<tablet::TabletPeerPtr> GetConsumerColocatedTabletPeer() {
    auto peers = ListTableActiveTabletPeers(
        consumer_cluster(), VERIFY_RESULT(GetColocatedDatabaseParentTableId(&consumer_cluster_)));
    SCHECK_EQ(peers.size(), 1U, IllegalState, "Expected one colocated tablet peer");
    return peers[0];
  }

  // Retention 0 puts the cutoff at the xCluster safe time.
  Status CompactConsumer() {
    const auto saved_retention_sec = FLAGS_timestamp_history_retention_interval_sec;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
    auto status = consumer_cluster()->CompactTablets();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) =
        saved_retention_sec;
    return status;
  }
};

// Base case, flag on, and index backfill replicated from source.
TEST_F(XClusterDDLReplicationIndexBackfillTest, ReplicatedFromSource) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateBaseTable());

  StringWaiterLogSink source_checkpoint_skip_log(
      "Skipping past-backfill checkpoint of xCluster stream");
  StringWaiterLogSink target_defer_backfill_log(
      "Skipping local index backfill for indexed_table");

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2 ASC)", kIndexName, kTableName, kCol));

  // Verify target local backfill is skipped.
  ASSERT_OK(source_checkpoint_skip_log.WaitFor(kTimeout));
  ASSERT_OK(target_defer_backfill_log.WaitFor(kTimeout));
  // Verify both producer and consumer are using the new filter.
  VerifyFilterTargetAppliedBit(/*expected=*/true);

  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  VerifyIndex("Replicated backfill index ready on consumer");

  const auto full_scan = Format(
      "/*+ IndexScan($0) */ SELECT key, $1 FROM $2 WHERE $1 >= 0 ORDER BY $1, key", kIndexName,
      kCol, kTableName);
  ASSERT_EQ(
      ASSERT_RESULT(producer_conn_->FetchAllAsString(full_scan)),
      ASSERT_RESULT(consumer_conn_->FetchAllAsString(full_scan)));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i % 7 FROM generate_series(501, 550) AS i", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(IndexCountStmt())), 550);
}

// Flag off, so the target falls back to the legacy behavior of running its own local backfill.
// Also verify changing the flag after the stream is created does not affect the backfill decision.
TEST_F(XClusterDDLReplicationIndexBackfillTest, LegacyLocalBackfill) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_enable_index_backfill_replication) = false;
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateBaseTable());

  StringWaiterLogSink target_local_backfill_log(
      "Using provided xcluster_backfill_hybrid_time");

  // Pause the replication to the target, and the source creates the index's stream first
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2 ASC)", kIndexName, kTableName, kCol));

  // Turn the flag on after the stream already exists, which should not affect backfill decision.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_enable_index_backfill_replication) = true;

  // Unblock the replication to the target and the target takes the local backfill path.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_OK(target_local_backfill_log.WaitFor(kTimeout));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  VerifyFilterTargetAppliedBit(/*expected=*/false);
  VerifyIndex("Local-backfill index ready on consumer");

  // New index should use the new setting.
  StringWaiterLogSink source_checkpoint_skip_log(
      "Skipping past-backfill checkpoint of xCluster stream");
  StringWaiterLogSink target_defer_backfill_log(
      "Skipping local index backfill for indexed_table");

  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2 DESC)", kIndexName2, kTableName, kCol));

  ASSERT_OK(source_checkpoint_skip_log.WaitFor(kTimeout));
  ASSERT_OK(target_defer_backfill_log.WaitFor(kTimeout));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  VerifyFilterTargetAppliedBit(/*expected=*/true, kIndexName2);
  VerifyIndex("Replicated-backfill index ready on consumer", kIndexName2);
}

// Ensure target must not finalize a replicated index backfill until the source's backfill writes
// has actually been replicated.
TEST_F(XClusterDDLReplicationIndexBackfillTest, TargetWaitsForReplicatedBackfill) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(CreateBaseTable());

  // Pause the replication to the target, and the source creates the index first.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE INDEX $0 ON $1($2 ASC)", kIndexName, kTableName, kCol));

  // Lag only the index's tablets. The base table and ddl_queue keep replicating, so the target runs
  // CREATE INDEX, but the index's backfill writes stay blocked.
  auto index_table = ASSERT_RESULT(
      GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", kIndexName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> index_tablets;
  ASSERT_OK(producer_client()->GetTabletsFromTableId(index_table.table_id(), 0, &index_tablets));
  std::string index_tablet_filter;
  for (const auto& tablet : index_tablets) {
    if (!index_tablet_filter.empty()) {
      index_tablet_filter += ",";
    }
    index_tablet_filter += tablet.tablet_id();
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = index_tablet_filter;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;

  // The target blocks in AddTableToXClusterTargetTask waiting for the index's backfill writes.
  StringWaiterLogSink target_wait_backfill_log("Waiting for xCluster safe time");
  ASSERT_OK(target_wait_backfill_log.WaitFor(kTimeout));

  // The index is not usable on the target while its backfill is still blocked.
  ASSERT_FALSE(ASSERT_RESULT(consumer_conn_->HasIndexScan(IndexCountStmt())));

  // Unblock the index's backfill writes; it catches up, is finalized, and is correct.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  VerifyFilterTargetAppliedBit(/*expected=*/true);
  VerifyIndex("Replicated backfill index ready on consumer after backfill unblocked");
}

// An UPDATE during the source's index backfill must leave no stale index entry on the target.
TEST_F(XClusterDDLReplicationIndexBackfillTest, ConcurrentUpdateDuringBackfill) {
  TestConcurrentUpdateDuringBackfill(/*colocated=*/false);
}

TEST_F(XClusterDDLReplicationIndexBackfillTest, ConcurrentUpdateDuringBackfillColocated) {
  TestConcurrentUpdateDuringBackfill(/*colocated=*/true);
}

// A colocated index's backfilled rows are older than its CREATE INDEX commit, which is where the
// ddl_queue holds the target's history cutoff. So the cutoff can pass backfill writes before the
// target has the index. Target compactions must keep them.
TEST_F(XClusterDDLReplicationIndexBackfillTest, TargetCompactionKeepsUpcomingColocatedIndex) {
  auto params = XClusterDDLReplicationTestBase::kDefaultParams;
  params.is_colocated = true;
  ASSERT_OK(SetUpClustersAndReplication(params));
  ASSERT_OK(CreateBaseTable());
  auto peer = ASSERT_RESULT(GetConsumerColocatedTabletPeer());

  // Let the backfill writes replicate, then let the source commit.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = true;
  ASSERT_OK(SET_FLAG(ysql_yb_test_block_index_phase, "postbackfill"));
  StringWaiterLogSink backfill_done_log("Completed backfilling the index table");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this]() {
    auto conn = ASSERT_RESULT(producer_cluster_.ConnectToDB(namespace_name));
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1($2 ASC)", kIndexName, kTableName, kCol));
  });
  ASSERT_OK(backfill_done_log.WaitFor(kTimeout));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(SET_FLAG(ysql_yb_test_block_index_phase, "none"));
  thread_holder.JoinAll();

  // This compaction shouldn't remove the index's backfill writes.
  const auto colocation_id = ASSERT_RESULT(GetSourceColocationId(kIndexName));
  ASSERT_NOK(peer->tablet_metadata()->GetTableInfo(colocation_id));
  ASSERT_OK(CompactConsumer());

  // Simulate a rollback of the index's CREATE INDEX. Between the rollback and next retry,
  // run another compaction, which also shouldn't remove the index's backfill writes.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  StringWaiterLogSink paused_log("DDL replication is paused due to repeated failures");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start) = false;
  ASSERT_OK(paused_log.WaitFor(kTimeout));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return !peer->tablet_metadata()->GetTableInfo(colocation_id).ok();
      },
      kTimeout, "Rollback removes the index from the target tablet"));
  ASSERT_OK(CompactConsumer());

  // Allow the next retry to succeed, and verify the backfill writes are still present.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  VerifyIndex("Replicated backfill index ready on consumer");
}

TEST_F(XClusterDDLReplicationTest, CreatePartitionSkipsDefaultPartitionScanOnTarget) {
  // CREATE TABLE ... PARTITION OF should skip scanning the default partition (since this scan was
  // already done on the source).
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(producer_conn_->Execute(R"(
    CREATE TABLE parted (key int PRIMARY KEY) PARTITION BY RANGE (key);
    CREATE TABLE parted_default PARTITION OF parted DEFAULT;
  )"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Forcefully insert a row on the target side that would cause a default partition scan to fail.
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = true"));
  ASSERT_OK(consumer_conn_->Execute("INSERT INTO parted VALUES (150)"));
  ASSERT_OK(consumer_conn_->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = false"));

  // Create a partition, it should skip the scan and thus proceed normally.
  ASSERT_OK(producer_conn_->Execute(
      "CREATE TABLE parted_p1 PARTITION OF parted FOR VALUES FROM (100) TO (200)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(
      ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>(
          "SELECT COUNT(*) FROM pg_class WHERE relname = 'parted_p1'")),
      1);

  ASSERT_OK(producer_conn_->Execute("INSERT INTO parted VALUES (120)"));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_EQ(ASSERT_RESULT(consumer_conn_->FetchRow<int64_t>("SELECT COUNT(*) FROM parted_p1")), 1);

  // Ensure that the source still has regular behaviour (does the scan).
  ASSERT_OK(producer_conn_->Execute("INSERT INTO parted VALUES (250)"));
  ASSERT_NOK_STR_CONTAINS(
      producer_conn_->Execute(
          "CREATE TABLE parted_p2 PARTITION OF parted FOR VALUES FROM (200) TO (300)"),
      "would be violated by some row");
}

class XClusterWalAnchorStreamTest : public XClusterDDLReplicationTest {
 public:
  void SetUp() override {
    // The source tservers refresh cdc_min_replicated_index on a timer, lower it so the WAL pin
    // check below observe fresh values quickly.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 1;
    XClusterDDLReplicationTest::SetUp();
  }

  Result<TableId> GetSourceTableId(const std::string& table_name) {
    auto table = VERIFY_RESULT(GetProducerTable(VERIFY_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", table_name))));
    return table->id();
  }

  Result<TableId> GetTargetTableId(const std::string& table_name) {
    auto table = VERIFY_RESULT(GetConsumerTable(VERIFY_RESULT(
        GetYsqlTable(&consumer_cluster_, namespace_name, /*schema_name=*/"", table_name))));
    return table->id();
  }

  Result<master::XClusterManager*> SourceXClusterManager() {
    auto* leader = VERIFY_RESULT(producer_cluster_.mini_cluster_->GetLeaderMiniMaster());
    return leader->catalog_manager_impl().GetXClusterManagerImpl();
  }

  // The WAL anchor stream id for source_table_id, or empty string if the table has no anchor.
  Result<std::string> GetWalAnchorStreamId(const TableId& source_table_id) {
    return VERIFY_RESULT(SourceXClusterManager())->TEST_GetWalAnchorStreamId(source_table_id);
  }

  Result<bool> HasWalAnchorStream(const TableId& source_table_id) {
    return !VERIFY_RESULT(GetWalAnchorStreamId(source_table_id)).empty();
  }

  Status WaitForWalAnchorDeletion(const TableId& source_table_id) {
    return LoggedWaitFor(
        [this, source_table_id]() -> Result<bool> {
          return !VERIFY_RESULT(HasWalAnchorStream(source_table_id));
        },
        kTimeout, Format("WAL anchor stream for $0 to be deleted", source_table_id));
  }

  Status WaitForNoSourceStreams(const TableId& source_table_id) {
    return LoggedWaitFor(
        [this, source_table_id]() -> Result<bool> {
          return VERIFY_RESULT(SourceStreamIdsForTable(source_table_id)).empty();
        },
        kTimeout, Format("all source streams for $0 to be deleted", source_table_id));
  }

  // Returns nullopt while the tserver's checkpoint map is stale.
  Result<std::optional<int64_t>> SourceXClusterMinRequiredIndex(const TableId& source_table_id) {
    SCHECK_EQ(
        producer_cluster_.mini_cluster_->num_tablet_servers(), 1, IllegalState,
        "Expected a single source tserver");
    auto* tserver = producer_cluster_.mini_cluster_->mini_tablet_server(0)->server();
    auto* cdc_service = down_cast<cdc::CDCServiceImpl*>(tserver->GetCDCService().get());

    int64_t min_index = std::numeric_limits<int64_t>::max();
    for (const auto& peer : tserver->tablet_manager()->GetTabletPeers()) {
      auto metadata = peer->tablet_metadata();
      if (!metadata || metadata->table_id() != source_table_id) {
        continue;
      }
      auto tablet_index = cdc_service->TryGetXClusterMinRequiredIndex(peer->tablet_id());
      if (!tablet_index) {
        return std::nullopt;
      }
      min_index = std::min(min_index, *tablet_index);
    }
    return min_index;
  }

  Status WaitForWalPinnedAtZero(const TableId& source_table_id) {
    return LoggedWaitFor(
        [this, source_table_id]() -> Result<bool> {
          auto min_index = VERIFY_RESULT(SourceXClusterMinRequiredIndex(source_table_id));
          return min_index.has_value() && *min_index == 0;
        },
        kTimeout, Format("WAL for $0 to be pinned at index 0 by the anchor", source_table_id));
  }

  Status WaitForWalUnpinned(const TableId& source_table_id) {
    return LoggedWaitFor(
        [this, source_table_id]() -> Result<bool> {
          auto min_index = VERIFY_RESULT(SourceXClusterMinRequiredIndex(source_table_id));
          return min_index.has_value() && *min_index > 0 &&
                 *min_index != std::numeric_limits<int64_t>::max();
        },
        kTimeout, Format("WAL for $0 to be released after anchor deletion", source_table_id));
  }

  Result<master::ListCDCStreamsResponsePB> ListSourceStreamsForTable(
      const TableId& source_table_id) {
    auto* leader = VERIFY_RESULT(producer_cluster_.mini_cluster_->GetLeaderMiniMaster());
    master::ListCDCStreamsRequestPB req;
    master::ListCDCStreamsResponsePB resp;
    req.set_table_id(source_table_id);
    RETURN_NOT_OK(leader->catalog_manager_impl().ListCDCStreams(&req, &resp));
    SCHECK(!resp.has_error(), IllegalState, "ListCDCStreams failed");
    return resp;
  }

  Result<std::set<std::string>> SourceStreamIdsForTable(const TableId& source_table_id) {
    const auto resp = VERIFY_RESULT(ListSourceStreamsForTable(source_table_id));

    std::set<std::string> stream_ids;
    for (const auto& stream : resp.streams()) {
      stream_ids.insert(stream.stream_id());
    }
    return stream_ids;
  }

  Result<std::set<std::string>> SourceWalAnchorStreamIdsForTable(const TableId& source_table_id) {
    const auto resp = VERIFY_RESULT(ListSourceStreamsForTable(source_table_id));

    std::set<std::string> stream_ids;
    for (const auto& stream : resp.streams()) {
      if (stream.xcluster_is_wal_anchor()) {
        stream_ids.insert(stream.stream_id());
      }
    }
    return stream_ids;
  }

  Result<size_t> CountAllSourceXClusterStreams() {
    auto* leader = VERIFY_RESULT(producer_cluster_.mini_cluster_->GetLeaderMiniMaster());
    master::ListCDCStreamsRequestPB req;
    master::ListCDCStreamsResponsePB resp;
    RETURN_NOT_OK(leader->catalog_manager_impl().ListCDCStreams(&req, &resp));
    SCHECK(!resp.has_error(), IllegalState, "ListCDCStreams failed");
    return static_cast<size_t>(resp.streams_size());
  }

  Result<bool> TargetHasPendingDeletionMarker(const TableId& target_table_id) {
    auto* leader = VERIFY_RESULT(consumer_cluster_.mini_cluster_->GetLeaderMiniMaster());
    auto table_info = leader->catalog_manager_impl().GetTableInfo(target_table_id);
    SCHECK(table_info != nullptr, NotFound, "Target table info not found");
    return table_info->LockForRead()
        ->pb.has_xcluster_pending_wal_anchor_deletion_source_table_id();
  }

  Status WaitForTargetDeletionMarkerCleared(const TableId& target_table_id) {
    return LoggedWaitFor(
        [this, target_table_id]() -> Result<bool> {
          return !VERIFY_RESULT(TargetHasPendingDeletionMarker(target_table_id));
        },
        kTimeout, "target WAL anchor stream deletion marker to be cleared");
  }

  // Simulate a target retry after a DDL/transaction rollback. Ensure that the anchor stream is
  // created, pinned at 0, and deleted after the target rolls back the DDL.
  void RunBaseCase(
      const std::function<Status()>& run_ddl, const std::string& table_name,
      const std::vector<TableName>& verify_tables) {
    // Keep the anchor around after commit so we can inspect later.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = true;
    // Fail the CREATE TABLE on the target after it has been added to replication.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

    ASSERT_OK(run_ddl());

    const auto source_table_id = ASSERT_RESULT(GetSourceTableId(table_name));
    ASSERT_OK(LoggedWaitFor(
        [this, source_table_id]() { return HasWalAnchorStream(source_table_id); }, kTimeout,
        "WAL anchor stream to be created"));
    const auto anchor_id_before = ASSERT_RESULT(GetWalAnchorStreamId(source_table_id));

    // Verify the target failed the DDL and rolled it back.
    ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

    // Allow the retry to succeed and the data replays from the anchored WAL.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
    ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
    ASSERT_OK(VerifyWrittenRecords(verify_tables));

    const auto target_table_id = ASSERT_RESULT(GetTargetTableId(table_name));

    // WAL_ANCHOR deletion is paused, so post-commit the anchor is still present, and same id.
    ASSERT_EQ(anchor_id_before, ASSERT_RESULT(GetWalAnchorStreamId(source_table_id)));
    ASSERT_EQ(ASSERT_RESULT(SourceStreamIdsForTable(source_table_id)).size(), 2);
    ASSERT_EQ(
        ASSERT_RESULT(SourceWalAnchorStreamIdsForTable(source_table_id)),
        std::set<std::string>{anchor_id_before});
    // Target still have the durable pending deletion marker.
    ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));
    // The anchor pins the WAL, the min required index for the table is held at 0.
    ASSERT_OK(WaitForWalPinnedAtZero(source_table_id));

    // Resume deletion, the anchor is cleaned up and the marker cleared, leaving just the regular
    // stream.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = false;
    ASSERT_OK(WaitForWalAnchorDeletion(source_table_id));
    ASSERT_OK(WaitForTargetDeletionMarkerCleared(target_table_id));
    ASSERT_EQ(ASSERT_RESULT(SourceStreamIdsForTable(source_table_id)).size(), 1);
    ASSERT_TRUE(ASSERT_RESULT(SourceWalAnchorStreamIdsForTable(source_table_id)).empty());
    // With the anchor gone, the WAL is no longer pinned at 0.
    ASSERT_OK(WaitForWalUnpinned(source_table_id));
  }
};

TEST_F(XClusterWalAnchorStreamTest, BasicRollbackThenRetrySucceeds) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kTableName = "anchor_basic";
  RunBaseCase(
      [&]() -> Status {
        RETURN_NOT_OK(producer_conn_->ExecuteFormat(
            "CREATE TABLE $0 (key int PRIMARY KEY, v int UNIQUE)", kTableName));
        return producer_conn_->ExecuteFormat(
            "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(1, 100) as i", kTableName);
      },
      /*table_name=*/kTableName, /*verify_tables=*/{kTableName});
}

TEST_F(XClusterWalAnchorStreamTest, CreateIndexBackfillRollbackThenRetrySucceeds) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kBaseTable = "anchor_idx_base";
  const auto kIndexName = "anchor_idx";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key int PRIMARY KEY, v int)", kBaseTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(1, 100) as i", kBaseTable));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  RunBaseCase(
      [&]() -> Status {
        return producer_conn_->ExecuteFormat("CREATE INDEX $0 ON $1(v ASC)",
                                             kIndexName, kBaseTable);
      },
      /*table_name=*/kIndexName, /*verify_tables=*/{kBaseTable});
}

TEST_F(XClusterWalAnchorStreamTest, TableRewriteRollbackThenRetrySucceeds) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto kBaseTable = "anchor_rewrite_base";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int, v int)", kBaseTable));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(1, 100) as i", kBaseTable));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // ADD PRIMARY KEY rewrites the table, creating a new table id with a new anchor under the same
  // name, table_name resolves to that new id after the DDL runs.
  RunBaseCase(
      [&]() -> Status {
        return producer_conn_->ExecuteFormat(
            "ALTER TABLE $0 ADD PRIMARY KEY (key ASC)", kBaseTable);
      },
      /*table_name=*/kBaseTable, /*verify_tables=*/{kBaseTable});
}

// Tests that the target gets every row when the table splits while the target keeps rolling back
// its CREATE TABLE.
TEST_F(XClusterWalAnchorStreamTest, SplitBeforeRollbackRetrySucceeds) {
  ASSERT_OK(SetUpClustersAndReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tablet_split_of_xcluster_replicated_tables) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  const auto kTableName = "anchor_split";
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key int PRIMARY KEY, v int) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(1, 100) as i", kTableName));
  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  const auto source_table_id = ASSERT_RESULT(GetSourceTableId(kTableName));
  ASSERT_OK(SplitTabletsOnce(producer_cluster_, source_table_id));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(101, 200) as i", kTableName));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));
}

// The stream created for a reconnecting table is not usable until its checkpoint lands. Until then
// the target must keep retrying, without leaking a stream per attempt.
TEST_F(XClusterWalAnchorStreamTest, ReconnectCheckpointFailureAndRetrySucceeds) {
  ASSERT_OK(SetUpClustersAndReplication());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_fail_table_stream_checkpoint) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 1;

  const auto kTableName = "anchor_reprovision_retry";
  ASSERT_OK(
      producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int PRIMARY KEY, v int)", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i * 2 FROM generate_series(1, 50) as i", kTableName));

  const auto source_table_id = ASSERT_RESULT(GetSourceTableId(kTableName));
  ASSERT_OK(LoggedWaitFor(
      [this, source_table_id]() { return HasWalAnchorStream(source_table_id); }, kTimeout,
      "WAL anchor stream to be created"));
  const auto anchor_id = ASSERT_RESULT(GetWalAnchorStreamId(source_table_id));

  ASSERT_OK(
      StringWaiterLogSink("Failing table stream checkpoint for testing").WaitFor(kTimeout));

  // The new table stream exists but is still is_checkpointing, so it is not usable.
  // it must stay stuck until the source finishes the checkpoint.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;

  // Wait for the old table stream's async DELETING cleanup so the count is stable at 2.
  ASSERT_OK(LoggedWaitFor(
      [this, source_table_id]() -> Result<bool> {
        return VERIFY_RESULT(SourceStreamIdsForTable(source_table_id)).size() == 2;
      },
      kTimeout, Format("source streams for $0 to settle at 2", source_table_id)));
  ASSERT_EQ(anchor_id, ASSERT_RESULT(GetWalAnchorStreamId(source_table_id)));
  ASSERT_OK(WaitForWalPinnedAtZero(source_table_id));

  // Target DDL retries are running, but the source refuses to hand out the is_checkpointing stream,
  // so the CREATE just keeps retrying.
  ASSERT_NOK_STR_CONTAINS(
      consumer_conn_->FetchAllAsString(Format("SELECT * FROM $0", kTableName)), "does not exist");
  ASSERT_EQ(ASSERT_RESULT(SourceStreamIdsForTable(source_table_id)).size(), 2);

  // Once the checkpoint can succeed, the next connect attempt gets the stream and the DDL goes
  // through replaying the WAL the anchor held.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_fail_table_stream_checkpoint) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{kTableName}));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = false;
  ASSERT_OK(WaitForWalAnchorDeletion(source_table_id));
  ASSERT_EQ(ASSERT_RESULT(SourceStreamIdsForTable(source_table_id)).size(), 1);
}

// The deletion task must be durable across a target master leader crash at either point of the
// two step deletion: before the anchor is deleted, and after the delete RPC but before the marker
// clear was durable.
TEST_F(XClusterWalAnchorStreamTest, GcTaskSurvivesTargetMasterRestart) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Pause deletion so the anchor + durable marker persist up to the first restart.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = true;

  const auto kTableName = "anchor_crash_before_gc";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int PRIMARY KEY)", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto source_table_id = ASSERT_RESULT(GetSourceTableId(kTableName));
  const auto target_table_id = ASSERT_RESULT(GetTargetTableId(kTableName));
  ASSERT_TRUE(ASSERT_RESULT(HasWalAnchorStream(source_table_id)));
  ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));

  // Crash between the DDL commit and the deletion. The marker is durable, so after recovery the
  // leader still sees it and the source still holds the anchor.
  ASSERT_OK(ASSERT_RESULT(consumer_cluster()->GetLeaderMiniMaster())->Restart());
  ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));
  ASSERT_TRUE(ASSERT_RESULT(HasWalAnchorStream(source_table_id)));

  // Let the recovered leader send the delete RPC, but stop it short of clearing the marker.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_wal_anchor_deletion_skip_marker_clear) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = false;
  ASSERT_OK(WaitForWalAnchorDeletion(source_table_id));
  ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));

  // Crash again, now after the RPC but before the marker clear was durable.
  ASSERT_OK(ASSERT_RESULT(consumer_cluster()->GetLeaderMiniMaster())->Restart());
  ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));

  // The task will resend the delete (an idempotent no-op since the anchor is already gone) and
  // then clear the marker.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_wal_anchor_deletion_skip_marker_clear) = false;
  ASSERT_OK(WaitForTargetDeletionMarkerCleared(target_table_id));
  ASSERT_FALSE(ASSERT_RESULT(HasWalAnchorStream(source_table_id)));
}

// Deleting the whole replication group while an anchor is still live tears down both the
// main and the anchor stream.
TEST_F(XClusterWalAnchorStreamTest, DeleteReplicationGroupTearsDownAnchor) {
  ASSERT_OK(SetUpClustersAndReplication());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = true;

  const auto kTableName = "anchor_drop_group";
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int PRIMARY KEY)", kTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  const auto source_table_id = ASSERT_RESULT(GetSourceTableId(kTableName));
  ASSERT_EQ(ASSERT_RESULT(SourceStreamIdsForTable(source_table_id)).size(), 2);

  ASSERT_OK(DeleteOutboundReplicationGroup());

  ASSERT_OK(WaitForNoSourceStreams(source_table_id));
}

class XClusterWalAnchorStreamTxnBlockTest : public XClusterWalAnchorStreamTest {
 public:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    // Sweep the hidden tables of dropped tables often, so that their anchors get dropped promptly
    // once cdc_wal_retention_time_secs elapses.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_parent_tablet_deletion_task_retry_secs) = 1;
    XClusterWalAnchorStreamTest::SetUp();
  }
};

// Make sure Create and Drop in one transaction works, including when the target rolls the DDL
// back. By the time the target connects the table again the source has already dropped it, so
// creating a stream on a hidden table has to work.
TEST_F(XClusterWalAnchorStreamTxnBlockTest, CreateAndDropSameTableInTxnLeavesNoStreams) {
  ASSERT_OK(SetUpClustersAndReplication());

  const auto baseline_streams = ASSERT_RESULT(CountAllSourceXClusterStreams());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  const auto kTableName = "anchor_create_drop_txn";
  ASSERT_OK(producer_conn_->Execute("BEGIN"));
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE TABLE $0 (key int PRIMARY KEY)", kTableName));
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP TABLE $0", kTableName));
  ASSERT_OK(producer_conn_->Execute("COMMIT"));

  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl) = false;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // The target never asks the source to delete the anchor of a dropped table, since it cannot tell
  // a committed drop from rollback. The source drops it once the hidden table
  // has outlived cdc_wal_retention_time_secs.
  // TODO(#33446): Distinguish commit vs rollback for CREATE+DROP in one txn so we can delete the
  // WAL anchor immediately instead of waiting for hidden-table expiry.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_wal_retention_time_secs) = 5;

  // No streams should leak.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(CountAllSourceXClusterStreams()) == baseline_streams;
      },
      kTimeout, "source xCluster streams to return to baseline after create+drop in one txn"));
}

TEST_F(XClusterWalAnchorStreamTxnBlockTest, AnchorsHeldPerTableInTransactionBlock) {
  ASSERT_OK(SetUpClustersAndReplication());

  // Keep anchors around after commit so we can inspect them.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = true;

  // Fail the second CREATE of the transaction block, so the first table is already created on the
  // target when the transaction rolls back.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) =
      "anchor_txn_b";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_ddl_queue_max_retries_per_ddl) = 1000;

  ASSERT_OK(producer_conn_->Execute(
      "BEGIN; "
      "CREATE TABLE anchor_txn_a (key int PRIMARY KEY, v int); "
      "CREATE TABLE anchor_txn_b (key int PRIMARY KEY, v int); "
      "COMMIT"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO anchor_txn_a SELECT i, i FROM generate_series(1, 50) as i"));
  ASSERT_OK(producer_conn_->Execute(
      "INSERT INTO anchor_txn_b SELECT i, i FROM generate_series(1, 50) as i"));

  ASSERT_OK(StringWaiterLogSink("Failed DDL operation as requested").WaitFor(kTimeout));

  // Allow the retry to roll forward off the anchored WAL.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching) = "";
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  struct AnchoredTable {
    TableId source_table_id;
    TableId target_table_id;
  };
  std::vector<AnchoredTable> tables;
  for (const auto& table_name : {"anchor_txn_a", "anchor_txn_b"}) {
    ASSERT_OK(VerifyWrittenRecords(std::vector<TableName>{table_name}));
    tables.push_back(
        {ASSERT_RESULT(GetSourceTableId(table_name)),
         ASSERT_RESULT(GetTargetTableId(table_name))});
  }

  // Every table got an anchor, a durable deletion marker, and its WAL pinned at 0.
  for (const auto& [source_table_id, target_table_id] : tables) {
    ASSERT_TRUE(ASSERT_RESULT(HasWalAnchorStream(source_table_id)));
    ASSERT_TRUE(ASSERT_RESULT(TargetHasPendingDeletionMarker(target_table_id)));
    ASSERT_OK(WaitForWalPinnedAtZero(source_table_id));
  }

  // Resume deletion, every anchor is cleaned up, every marker cleared, and no WAL stays pinned.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_pause_wal_anchor_deletion) = false;
  for (const auto& [source_table_id, target_table_id] : tables) {
    ASSERT_OK(WaitForWalAnchorDeletion(source_table_id));
    ASSERT_OK(WaitForTargetDeletionMarkerCleared(target_table_id));
    ASSERT_OK(WaitForWalUnpinned(source_table_id));
  }
}

// Covers the interaction between a replicated CREATE TABLE that is waiting for the xCluster safe
// time to advance and a pause of the replication group. Pausing is the first step of failover, and
// it waits for every poller to report that it has stopped -- but in automatic DDL mode the
// ddl_queue poller is pinned inside the very DDL that is waiting here, so the two wait on each
// other. xcluster_kill_ddl_queue_pg_connection_on_pause breaks the cycle by terminating the
// backend running the DDL.
class XClusterDDLReplicationStuckCreateTablePauseTest : public XClusterDDLReplicationTest {
 protected:
  static constexpr auto kStuckTableName = "table_stuck_in_create";

  void SetUp() override {
    TEST_SETUP_SUPER(XClusterDDLReplicationTest);
    // Default is one hour. Shrink it so that the run where the create is left to time out on its
    // own stays within the test harness timeout.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_automatic_target_create_table_ddl_rpc_timeout_sec) =
        60 * kTimeMultiplier;
  }

  // Leaves a replicated CREATE TABLE parked in AddTableToXClusterTargetTask's safe time wait, with
  // the ddl_queue poller pinned inside the DDL.
  void WedgeReplicatedCreateTable() {
    // Block all replication so the source's DDL does not reach the target yet.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;

    ASSERT_OK(producer_conn_->ExecuteFormat(
        "CREATE TABLE $0(key int PRIMARY KEY, val int)", kStuckTableName));

    // Lag only the new table's tablets. ddl_queue keeps flowing, so the target runs the replicated
    // CREATE TABLE, but the new table's tablets never report a safe time. The target master's
    // AddTableToXClusterTargetTask then parks in WaitForXClusterSafeTimeCaughtUp, and the ddl_queue
    // poller stays pinned inside the CREATE TABLE that is waiting on it.
    auto stuck_table = ASSERT_RESULT(
        GetYsqlTable(&producer_cluster_, namespace_name, /*schema_name=*/"", kStuckTableName));
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> stuck_tablets;
    ASSERT_OK(producer_client()->GetTabletsFromTableId(stuck_table.table_id(), 0, &stuck_tablets));
    std::string stuck_tablet_filter;
    for (const auto& tablet : stuck_tablets) {
      if (!stuck_tablet_filter.empty()) {
        stuck_tablet_filter += ",";
      }
      stuck_tablet_filter += tablet.tablet_id();
    }
    ASSERT_FALSE(stuck_tablet_filter.empty());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) =
        stuck_tablet_filter;

    // Wait until the target master is parked in the safe time wait.
    ASSERT_OK(StringWaiterLogSink("Waiting for xCluster safe time").WaitFor(kTimeout));
  }
};

// Terminating the ddl_queue handler's Postgres backend releases a poller that is pinned inside a
// replicated DDL, so the pause -- and therefore a failover -- can complete instead of waiting for
// the create table timeout.
TEST_F(XClusterDDLReplicationStuckCreateTablePauseTest, PauseTerminatesStuckDdlBackend) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_kill_ddl_queue_pg_connection_on_pause) = true;

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_NO_FATALS(WedgeReplicatedCreateTable());

  // The pause must complete well inside the create's own timeout, which is what it would otherwise
  // have to wait for.
  // All log sinks must exist before the pause: the terminate, the resulting DDL failure and the
  // master task ending can all happen while SetReplicationEnabled is still blocked waiting for the
  // poller to report paused.
  StringWaiterLogSink terminated_log("Terminated PostgreSQL backend");
  StringWaiterLogSink ddl_aborted_log("Error when running DDL");
  // The task id sits between the two parts of interest, so match with a regex rather than a
  // substring. RegexWaiterLogSink uses regex_match, so the pattern has to cover the whole line.
  RegexWaiterLogSink add_table_task_failed_log(".*AddTableToXClusterTargetTask.*Task failed.*");
  RegexWaiterLogSink add_table_task_ended_log(".*AddTableToXClusterTargetTask.*Task ended.*");

  // Without the fix, SetReplicationEnabled will fail
  ASSERT_OK(SetReplicationEnabled(
      /*is_enabled=*/false, MonoDelta::FromSeconds(15 * kTimeMultiplier)));
  ASSERT_OK(terminated_log.WaitFor(kTimeout));

  // The stuck create was aborted rather than left waiting for its own timeout.
  ASSERT_OK(ddl_aborted_log.WaitFor(kTimeout));

  // The master side stops too: the aborted DDL rolls back and drops the half-built table, and
  // closing the table aborts its pending tasks ("Table closing"), which ends
  // AddTableToXClusterTargetTask. After EndTask the task is in a terminal state, so
  // WaitForXClusterSafeTimeCaughtUp cannot be scheduled again -- any further attempt would log
  // "Task already ended" instead of running.
  ASSERT_OK(add_table_task_failed_log.WaitFor(kTimeout));
  ASSERT_OK(add_table_task_ended_log.WaitFor(kTimeout));
}

// A ddl_queue tablet leader change while a replicated DDL is stuck leaves the old poller behind
// until the DDL finishes. The pause must still complete, which requires killing that poller's
// backend too.
TEST_F(XClusterDDLReplicationStuckCreateTablePauseTest, PauseTerminatesOrphanedPollerBackend) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_kill_ddl_queue_pg_connection_on_pause) = true;

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_NO_FATALS(WedgeReplicatedCreateTable());

  // A forced step down re-elects the leader with a new term, which makes the consumer replace the
  // poller. The old poller is inside the stuck DDL, so its shutdown is deferred.
  StringWaiterLogSink shutdown_deferred_log(
      "DDL queue handler is running, it will complete the shutdown once done");
  ASSERT_OK(StepDownDdlQueueTablet(consumer_cluster_));
  ASSERT_OK(shutdown_deferred_log.WaitFor(kTimeout));

  StringWaiterLogSink terminated_log("Terminated PostgreSQL backend");
  StringWaiterLogSink shutdown_completed_log("DDL queue handler finished, completing shutdown");

  ASSERT_OK(SetReplicationEnabled(
      /*is_enabled=*/false, MonoDelta::FromSeconds(15 * kTimeMultiplier)));
  ASSERT_OK(terminated_log.WaitFor(kTimeout));
  ASSERT_OK(shutdown_completed_log.WaitFor(kTimeout));
}

// The ddl_queue poller must not be treated as stuck (a DFATAL in debug builds) when running long
// running DDLs.
TEST_F(XClusterDDLReplicationStuckCreateTablePauseTest, LongRunningDdlIsNotStuck) {
  const auto kStuckSecs = 2 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_poller_task_delay_considered_stuck_secs) = kStuckSecs;
  // Keep the failure backoff of the data pollers below the stuck threshold.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_failure_delay_exponent) = 8;

  ASSERT_OK(SetUpClustersAndReplication());

  StringWaiterLogSink stuck_log("XCluster Poller has not executed any tasks");
  ASSERT_NO_FATALS(WedgeReplicatedCreateTable());

  SleepFor(2s * kStuckSecs);
  ASSERT_FALSE(stuck_log.IsEventOccurred());

  // Let the create finish.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = "";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Ensure that the DDL was able to replicate without ddl_queue handler getting killed.
  ASSERT_TRUE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(
      Format("SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kStuckTableName))));
  ASSERT_FALSE(stuck_log.IsEventOccurred());
}

// Restarting the target tserver while the source is down leaves it with no source client. Pausing
// must still succeed (failover depends on it), so disabled streams get pollers without one.
TEST_F(XClusterDDLReplicationTest, PauseSucceedsWithPauseOnlyPollers) {
  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_NO_FATALS(KillSourceAndRestartTargetTServer());

  ASSERT_OK(SetReplicationEnabled(
      /*is_enabled=*/false, MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  // Bring the source back, resume, and check replication picks back up.
  {
    TEST_SetThreadPrefixScoped prefix_se("P");
    ASSERT_OK(producer_cluster()->StartSync());
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_read_rpc_timeout_ms) = 30000;
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));

  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name);
}

// A replicated DROP TABLE blocks on the target while the target master removes the table from
// replication, which includes deleting its stream on the source.
class XClusterDDLReplicationStuckDropTablePauseTest
    : public XClusterDDLReplicationStuckCreateTablePauseTest {
 protected:
  static constexpr auto kDroppedTableName = "table_stuck_in_drop";
};

TEST_F(XClusterDDLReplicationStuckDropTablePauseTest, PauseTerminatesStuckDropTable) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_kill_ddl_queue_pg_connection_on_pause) = true;

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0(key int PRIMARY KEY, val int)", kDroppedTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Hold replication while the source runs its own DROP TABLE, so that only the target's
  // replicated DROP TABLE reaches the sync point registered below.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(producer_conn_->ExecuteFormat("DROP TABLE $0", kDroppedTableName));

  // Stall the target master's DeleteTable right before it removes the table from replication.
  CountDownLatch drop_stalled(1), release_drop(1);
  SyncPoint::GetInstance()->SetCallBack(
      "DeleteTableInternal::FailAfterTableMarkedInSysCatalog", [&](void*) {
        drop_stalled.CountDown();
        release_drop.Wait();
      });
  SyncPoint::GetInstance()->EnableProcessing();
  auto release = ScopeExit([&] {
    release_drop.CountDown();
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_TRUE(drop_stalled.WaitFor(kTimeout));

  StringWaiterLogSink terminated_log("Terminated PostgreSQL backend");
  StringWaiterLogSink ddl_aborted_log("Error when running DDL");

  // Without the fix, SetReplicationEnabled will fail.
  ASSERT_OK(SetReplicationEnabled(
      /*is_enabled=*/false, MonoDelta::FromSeconds(15 * kTimeMultiplier)));
  ASSERT_OK(terminated_log.WaitFor(kTimeout));
  ASSERT_OK(ddl_aborted_log.WaitFor(kTimeout));

  // Let the stalled DeleteTable finish, then resume and check replication picks back up.
  release_drop.CountDown();
  ASSERT_OK(ToggleUniverseReplication(
      consumer_cluster(), consumer_client(), kReplicationGroupId, /*is_enabled=*/true));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());
  ASSERT_FALSE(ASSERT_RESULT(consumer_conn_->FetchRow<bool>(
      Format("SELECT EXISTS(SELECT 1 FROM pg_class WHERE relname = '$0')", kDroppedTableName))));

  auto producer_table_name = ASSERT_RESULT(CreateYsqlTable(
      /*idx=*/1, /*num_tablets=*/3, &producer_cluster_));
  InsertRowsIntoProducerTableAndVerifyConsumer(producer_table_name);
}

// A replicated CREATE INDEX blocks on the target while the target master's
// AddTableToXClusterTargetTask fetches the index's stream checkpoint from the source.
class XClusterDDLReplicationStuckCreateIndexPauseTest
    : public XClusterDDLReplicationStuckCreateTablePauseTest {
 protected:
  static constexpr auto kIndexedTableName = "table_for_stuck_index";
};

TEST_F(XClusterDDLReplicationStuckCreateIndexPauseTest, PauseTerminatesStuckCreateIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_kill_ddl_queue_pg_connection_on_pause) = true;

  ASSERT_OK(SetUpClustersAndReplication());
  ASSERT_OK(producer_conn_->ExecuteFormat(
      "CREATE TABLE $0(key int PRIMARY KEY, val int)", kIndexedTableName));
  ASSERT_OK(WaitForSafeTimeToAdvanceToNow());

  // Hold replication while the source runs its own CREATE INDEX, so that only the target's
  // replicated CREATE INDEX reaches the sync point registered below.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
  ASSERT_OK(producer_conn_->ExecuteFormat("CREATE INDEX ON $0(val)", kIndexedTableName));

  // Make the target master's task never return from its call to the source.
  SyncPoint::GetInstance()->SetCallBack(
      "AddTableToXClusterTargetTask::RunInternal::BeforeBootstrap",
      [](void* abandon_task) { *static_cast<bool*>(abandon_task) = true; });
  SyncPoint::GetInstance()->EnableProcessing();
  auto clear = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });
  StringWaiterLogSink task_stuck_log("Task will be stuck");

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0;
  ASSERT_OK(task_stuck_log.WaitFor(kTimeout));

  StringWaiterLogSink terminated_log("Terminated PostgreSQL backend");
  StringWaiterLogSink ddl_aborted_log("Error when running DDL");

  // Without the fix, SetReplicationEnabled will fail.
  ASSERT_OK(SetReplicationEnabled(
      /*is_enabled=*/false, MonoDelta::FromSeconds(15 * kTimeMultiplier)));
  ASSERT_OK(terminated_log.WaitFor(kTimeout));
  ASSERT_OK(ddl_aborted_log.WaitFor(kTimeout));
}

}  // namespace yb
