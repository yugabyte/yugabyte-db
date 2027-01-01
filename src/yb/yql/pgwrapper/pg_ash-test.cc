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

#include "yb/ash/wait_state.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/debug.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

using namespace std::chrono_literals;
using namespace std::literals;

namespace yb::pgwrapper {

using RPCs = std::vector<ash::PggateRPC>;

namespace {

const auto kDatabaseName = "yugabyte"s;

// Convert list of rpcs to csv
std::string ConvertToCSV(const RPCs& rpcs) {
  std::ostringstream oss;
  for (const auto& rpc : rpcs) {
    if (oss.tellp()) {
        oss << ",";
    }
    oss << rpc;
  }
  return oss.str();
}

class PgAshTest : public LibPqTestBase {
 public:
  virtual ~PgAshTest() = default;

  void SetUp() override {
    LibPqTestBase::SetUp();

    conn_ = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.push_back(
        Format("--ysql_num_shards_per_tserver=$0", kTabletsPerServer));
    options->extra_tserver_flags.push_back(
        Format("--ysql_num_shards_per_tserver=$0", kTabletsPerServer));
    options->extra_tserver_flags.push_back("--ysql_yb_enable_ash=true");
    options->extra_tserver_flags.push_back(Format("--ysql_yb_ash_sampling_interval_ms=$0",
        kSamplingIntervalMs));
  }

 protected:
  Status RunInsertsAndSelects(MonoDelta sleep_duration) {
    RETURN_NOT_OK(conn_->Execute("CREATE TABLE t (key INT PRIMARY KEY, value TEXT)"));

    thread_holder_.AddThreadFunctor([this, &stop = thread_holder_.stop_flag()] {
      auto conn = ASSERT_RESULT(Connect());
      for (int i = 0; !stop; i++) {
        ASSERT_OK(conn.Execute(yb::Format("INSERT INTO t (key, value) VALUES ($0, 'v-$0')", i)));
      }
    });
    thread_holder_.AddThreadFunctor([this, &stop = thread_holder_.stop_flag()] {
      auto conn = ASSERT_RESULT(Connect());
      for (int i = 0; !stop; i++) {
        auto values = ASSERT_RESULT(
            conn.FetchRows<std::string>(yb::Format("SELECT value FROM t where key = $0", i)));
      }
    });

    SleepFor(sleep_duration);
    thread_holder_.Stop();

    return Status::OK();
  }

  Status StopAshSampling() {
    // Set the sampling interval to 1 hour, should be enough time for tests to complete before
    // the next sampling
    RETURN_NOT_OK(cluster_->SetFlagOnTServers("ysql_yb_ash_sampling_interval_ms", "3600000"));
    SleepFor(kSamplingIntervalMs * 2ms);
    return Status::OK();
  }

  std::optional<PGConn> conn_;
  TestThreadHolder thread_holder_;
  static constexpr int kTabletsPerServer = 1;
  static constexpr int kSamplingIntervalMs = 50;
};

class PgAshMasterMetadataSerializerTest : public PgAshTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ false);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ false);
    PgAshTest::UpdateMiniClusterOptions(options);
  }
};

class PgAshSingleNode : public PgAshTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->replication_factor = 1;
    PgAshTest::UpdateMiniClusterOptions(options);
  }

  int GetNumMasters() const override {
    return 1;
  }

  int GetNumTabletServers() const override {
    return 1;
  }
};

class PgAshVectorIndexTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshSingleNode::UpdateMiniClusterOptions(options);
    // A vector index search is fast, so it is unlikely to be in-flight when the sampler runs.
    // Force it to linger in the wait state long enough for the sampler to catch it reliably.
    options->extra_tserver_flags.push_back(Format(
        "--TEST_yb_ash_wait_code_to_sleep_at=$0",
        std::to_underlying(ash::WaitStateCode::kVectorIndex_Search)));
    options->extra_tserver_flags.push_back(Format(
        "--TEST_yb_ash_sleep_at_wait_state_ms=$0", 2 * kSamplingIntervalMs));
  }
};

class PgAshRelationOidTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshSingleNode::UpdateMiniClusterOptions(options);
    // A read is fast, so it is unlikely to be in-flight when the sampler runs. Force it to
    // linger in the wait state long enough for the sampler to catch it reliably.
    options->extra_tserver_flags.push_back(Format(
        "--TEST_yb_ash_wait_code_to_sleep_at=$0,$1,$2",
        std::to_underlying(ash::WaitStateCode::kCatalogRead),
        std::to_underlying(ash::WaitStateCode::kTableRead),
        std::to_underlying(ash::WaitStateCode::kStorageFlush)));
    options->extra_tserver_flags.push_back(Format(
        "--TEST_yb_ash_sleep_at_wait_state_ms=$0", 2 * kSamplingIntervalMs));
  }
};

class PgAshMinRunningHybridTimeTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshSingleNode::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--transaction_min_running_check_delay_ms=0");
    options->extra_tserver_flags.push_back("--transaction_min_running_check_interval_ms=50");
    options->extra_tserver_flags.push_back(Format(
        "--TEST_inject_txn_get_status_delay_ms=$0", 4 * kTimeMultiplier * kSamplingIntervalMs));
    options->extra_tserver_flags.push_back(
      "--ysql_yb_disable_wait_for_backends_catalog_version=true");
    options->extra_tserver_flags.push_back("--index_backfill_wait_for_old_txns_ms=30000");
  }
};

class PgAshWritePipeliningTest : public PgAshTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--allowed_preview_flags_csv=ysql_enable_write_pipelining");
    options->extra_tserver_flags.push_back("--ysql_enable_write_pipelining=true");
    // Slow the follower ack so the WaitForAsyncWrite RPC actually parks; otherwise the write is
    // usually replicated before it even arrives.
    options->extra_tserver_flags.push_back(Format(
        "--TEST_delay_update_consensus_requests_ms=$0", 2 * kTimeMultiplier * kSamplingIntervalMs));
  }
};

class YbAshV2Test : public PgAshSingleNode {
 public:
  YbAshV2Test() : circular_buffer_size_kb_(16 * 1024) {}
  explicit YbAshV2Test(int circular_buffer_size_kb)
      : circular_buffer_size_kb_(circular_buffer_size_kb) {}

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(Format(
        "--ysql_yb_ash_circular_buffer_size=$0", circular_buffer_size_kb_));
    PgAshSingleNode::UpdateMiniClusterOptions(options);
  }

 protected:
  static constexpr auto kWorkloadRunningTimeSecs = 10;
  const int circular_buffer_size_kb_;
};

class YbAshV2TestWithCircularBufferSize : public YbAshV2Test,
                                          public ::testing::WithParamInterface<int> {
 public:
  YbAshV2TestWithCircularBufferSize() : YbAshV2Test(GetParam()) {}
};

class PgWaitEventAuxTest : public PgAshSingleNode {
 public:
  explicit PgWaitEventAuxTest(std::reference_wrapper<const RPCs> rpc_list)
      : rpc_list_(rpc_list) {}

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(Format("--TEST_yb_ash_sleep_at_wait_state_ms=$0",
        2 * kTimeMultiplier * kSamplingIntervalMs));

    options->extra_tserver_flags.push_back(Format(
        "--TEST_yb_test_wait_event_aux_to_sleep_at_csv=$0", ConvertToCSV(rpc_list_)));

    PgAshSingleNode::UpdateMiniClusterOptions(options);
  }

 protected:
  Status CheckWaitEventAux() {
    const auto rows = VERIFY_RESULT(conn_->FetchRows<std::string>(
        "SELECT DISTINCT(wait_event_aux) FROM yb_active_session_history WHERE "
        "wait_event_aux IS NOT NULL"));
    SCHECK(!rows.empty(), IllegalState, "No RPC found in ASH");
    for (const auto& rpc : rpc_list_) {
      const auto rpc_name = ToString(rpc).erase(0, 1);
      const auto rpc_found = std::find(rows.begin(), rows.end(), rpc_name) != rows.end();
      SCHECK(rpc_found, IllegalState, Format("The RPC $0 is not found in ASH", rpc_name));
    }
    return Status::OK();
  }

 private:
  const RPCs& rpc_list_;
};

class PgBgWorkersTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.push_back("--enable_pg_cron=true");
    options->extra_tserver_flags.push_back("--enable_pg_cron=true");
    options->extra_tserver_flags.push_back(
        "--ysql_pg_conf_csv=cron.yb_job_list_refresh_interval=1");
    options->extra_tserver_flags.push_back("--ysql_yb_enable_query_diagnostics=true");
    options->extra_tserver_flags.push_back(Format("--TEST_yb_ash_wait_code_to_sleep_at=$0",
        std::to_underlying(ash::WaitStateCode::kCatalogRead)));
    options->extra_tserver_flags.push_back(Format("--TEST_yb_ash_sleep_at_wait_state_ms=$0",
        2 * kSamplingIntervalMs));
    // Disable auto analyze because it changes the query plan of test: ValidateBgWorkers.
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    PgAshSingleNode::UpdateMiniClusterOptions(options);
  }
};

class PgWaitOnConflictAshTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshSingleNode::UpdateMiniClusterOptions(options);
    // Short refresh so several wait-queue refresh retries fire during the test window.
    options->extra_tserver_flags.push_back("--refresh_waiter_timeout_ms=200");
  }
};

struct Configuration {
  const RPCs rpc_list = {};
  const std::vector<std::string> tserver_flags = {};
  const std::vector<std::string> master_flags = {};
};

// Test for RPCs that are fired during database related queries
const Configuration kNewDatabaseRPCs{
  .rpc_list = {
    ash::PggateRPC::kCreateDatabase,
    ash::PggateRPC::kGetNewObjectId,
    ash::PggateRPC::kAlterDatabase,
    ash::PggateRPC::kDeleteDBSequences,
    ash::PggateRPC::kDropDatabase,
    ash::PggateRPC::kGetTserverCatalogVersionInfo}};

// Test for ReserveOids RPC which is only fired when the gflag
// ysql_enable_pg_per_database_oid_allocator is false
const Configuration kOldDatabaseRPCs{
  .rpc_list = {
    ash::PggateRPC::kReserveOids},
  .tserver_flags = {"--ysql_enable_pg_per_database_oid_allocator=false"},
  .master_flags = {"--ysql_enable_pg_per_database_oid_allocator=false"}};

// Test for RPCs which are fired with DDL queries related to a table
const Configuration kTableRPCs{
  .rpc_list = {
    ash::PggateRPC::kCreateTable,
    ash::PggateRPC::kOpenTable,
    ash::PggateRPC::kAlterTable,
    ash::PggateRPC::kIsObjectPartOfXRepl,
    ash::PggateRPC::kTruncateTable,
    ash::PggateRPC::kDropTable}};

// Test for RPCs which are fired with queries related to an index
const Configuration kIndexRPCs{
  .rpc_list = {
    ash::PggateRPC::kBackfillIndex,
    ash::PggateRPC::kGetIndexBackfillProgress,
    ash::PggateRPC::kWaitForBackendsCatalogVersion},
  .tserver_flags = {
    "--ysql_yb_test_block_index_phase=indisvalid",
    "--ysql_disable_index_backfill=false",
    "--enable_object_locking_for_table_locks=false",
    "--ysql_yb_ddl_transaction_block_enabled=false",
    "--ysql_yb_enable_ddl_savepoint_support=false",
    "--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=false",
    "--ysql_enable_concurrent_ddl=false"}};

// Test for RPCs which are fired with queries related to replication slots
const Configuration kReplicationRPCs{
  .rpc_list = {
    ash::PggateRPC::kCreateReplicationSlot,
    ash::PggateRPC::kDropReplicationSlot,
    ash::PggateRPC::kGetReplicationSlot,
    ash::PggateRPC::kListReplicationSlots},
  .tserver_flags = {"--ysql_cdc_active_replication_slot_window_ms=0"}};

// Test for RPCs which are fired with queries related to tablegroups
const Configuration kTablegroupRPCs{
  .rpc_list = {
    ash::PggateRPC::kCreateTablegroup,
    ash::PggateRPC::kDropTablegroup}};

// Test for RPCs which are fired with queries related to tablespace
const Configuration kTablespaceRPCs{
  .rpc_list = {
    ash::PggateRPC::kValidatePlacement}};

// Test for RPCs which are fired with queries related to sequences
const Configuration kSequenceRPCs{
  .rpc_list = {
    ash::PggateRPC::kInsertSequenceTuple,
    ash::PggateRPC::kUpdateSequenceTuple,
    ash::PggateRPC::kFetchSequenceTuple,
    ash::PggateRPC::kReadSequenceTuple,
    ash::PggateRPC::kDeleteSequenceTuple}};

// Test for RPCs which are fired with queries related to profiles
const Configuration kProfileRPCs{
  .rpc_list = {
    ash::PggateRPC::kCheckIfPitrActive},
  .tserver_flags = {"--ysql_enable_profile=true"}};

// Test for RPCs which are fired with misc queries, these are mostly callable PG functions
const Configuration kMiscRPCs{
  .rpc_list = {
    ash::PggateRPC::kGetLockStatus,
    ash::PggateRPC::kListLiveTabletServers,
    ash::PggateRPC::kGetTableDiskSize,
    ash::PggateRPC::kTabletsMetadata,
    ash::PggateRPC::kYCQLStatementStats,
    ash::PggateRPC::kServersMetrics,
    ash::PggateRPC::kListClones}};

// Test for RPCs which are related to parallel query execution
const Configuration kParallelRPCs{
  .rpc_list = {
    ash::PggateRPC::kTabletServerCount,
    ash::PggateRPC::kGetTableKeyRanges}};

// Test for RPCs which are related to tablet splitting
const Configuration kTabletSplitRPCs{
  .rpc_list = {
    ash::PggateRPC::kGetTablePartitionList},
  // The harness default of 0 lets the child's post-split compaction move its history cutoff past
  // the read time of a concurrent SELECT, which then fails with "Snapshot too old".
  .tserver_flags = {
    "--timestamp_history_retention_interval_sec=3600"},
  .master_flags = {
    "--enable_automatic_tablet_splitting=true",
    "--tablet_split_low_phase_shard_count_per_node=2",
    "--tablet_split_low_phase_size_threshold_bytes=0"}};

// Test for RPCs which are related to PG Cron
const Configuration kPgCronRPCs{
  .rpc_list = {
    ash::PggateRPC::kCronGetLastMinute,
    ash::PggateRPC::kCronSetLastMinute},
  .tserver_flags = {
    "--enable_pg_cron=true",
    "--pg_cron_leadership_refresh_sec=1",
    "--pg_cron_leader_lease_sec=2",
    "--ysql_pg_conf_csv=cron.yb_job_list_refresh_interval=1"},
  .master_flags = {
    "--enable_pg_cron=true"}};

const Configuration kPgCDCRPCs{
  .rpc_list = {
    ash::PggateRPC::kInitVirtualWALForCDC,
    ash::PggateRPC::kGetLagMetrics,
    ash::PggateRPC::kUpdatePublicationTableList,
    ash::PggateRPC::kGetConsistentChanges,
    ash::PggateRPC::kDestroyVirtualWALForCDC,
    ash::PggateRPC::kUpdateAndPersistLSN},
  .tserver_flags = {
     "--cdcsdk_publication_list_refresh_interval_secs=1"
  }};

template <const Configuration& Config>
class ConfigurableTest : public PgWaitEventAuxTest {
 public:
  ConfigurableTest() : PgWaitEventAuxTest(Config.rpc_list) {}

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    for (const auto& flag : Config.tserver_flags) {
      options->extra_tserver_flags.push_back(flag);
    }
    for (const auto& flag : Config.master_flags) {
      options->extra_master_flags.push_back(flag);
    }
    PgWaitEventAuxTest::UpdateMiniClusterOptions(options);
  }
};

using PgNewDatabaseWaitEventAux = ConfigurableTest<kNewDatabaseRPCs>;
using PgOldDatabaseWaitEventAux = ConfigurableTest<kOldDatabaseRPCs>;
using PgTableWaitEventAux = ConfigurableTest<kTableRPCs>;
using PgIndexWaitEventAux = ConfigurableTest<kIndexRPCs>;
using PgReplicationWaitEventAux = ConfigurableTest<kReplicationRPCs>;
using PgTablegroupWaitEventAux = ConfigurableTest<kTablegroupRPCs>;
using PgTablespaceWaitEventAux = ConfigurableTest<kTablespaceRPCs>;
using PgSequenceWaitEventAux = ConfigurableTest<kSequenceRPCs>;
using PgProfileWaitEventAux = ConfigurableTest<kProfileRPCs>;
using PgMiscWaitEventAux = ConfigurableTest<kMiscRPCs>;
using PgParallelWaitEventAux = ConfigurableTest<kParallelRPCs>;
using PgTabletSplitWaitEventAux = ConfigurableTest<kTabletSplitRPCs>;
using PgCronWaitEventAux = ConfigurableTest<kPgCronRPCs>;
using PgCDCWaitEventAux = ConfigurableTest<kPgCDCRPCs>;

// Fixture for nested query tracking tests. SetUp creates tables, a trigger, and
// runs a discovery query with pgss=all to capture both outer and inner query_ids.
class PgAshNestedQueryTracking : public PgAshSingleNode {
 public:
  void SetUp() override {
    PgAshSingleNode::SetUp();

    ASSERT_OK(conn_->Execute("CREATE TABLE trig_data (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn_->Execute("CREATE TABLE trig_outer (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn_->Execute("CREATE TABLE trig_result (k INT, v INT)"));

    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO trig_data SELECT i, i FROM generate_series(1, $0) i", kNumRows));

    // Trigger fires a nested INSERT per row, exercising the (query_id, plan_id)
    // stack push/pop at nested_level > 0.
    ASSERT_OK(conn_->Execute(
        "CREATE OR REPLACE FUNCTION inner_fn() RETURNS TRIGGER AS $$ "
        "BEGIN "
        "  INSERT INTO trig_result SELECT k, v FROM trig_data WHERE k = NEW.k; "
        "  RETURN NEW; "
        "END; $$ LANGUAGE plpgsql"));

    ASSERT_OK(conn_->Execute(
        "CREATE TRIGGER trg_inner AFTER INSERT ON trig_outer "
        "FOR EACH ROW EXECUTE FUNCTION inner_fn()"));

    // Discovery run: pgss=all captures both outer and inner query_ids.
    ASSERT_OK(conn_->Execute("SET pg_stat_statements.track = 'all'"));
    ASSERT_OK(conn_->Execute("SET yb_pg_stat_plans_track = 'all'"));
    ASSERT_OK(conn_->Execute(kOuterQuery));

    outer_query_id_ = ASSERT_RESULT(conn_->FetchRow<int64_t>(
        "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO trig_outer%'"));
    inner_query_id_ = ASSERT_RESULT(conn_->FetchRow<int64_t>(
        "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO trig_result%'"));
  }

 protected:
  // Resets stats, applies the given pgss/qpm config, runs the outer query, and
  // verifies the outer query is always tracked (top-level, so both PGSS and QPM
  // always capture it).
  Status ResetAndRun(std::string_view pgss_track, std::string_view qpm_track) {
    RETURN_NOT_OK(conn_->Execute("TRUNCATE trig_outer, trig_result"));
    RETURN_NOT_OK(conn_->Fetch("SELECT pg_stat_statements_reset()"));
    RETURN_NOT_OK(conn_->Fetch("SELECT yb_pg_stat_plans_reset(NULL, NULL, NULL, NULL)"));

    RETURN_NOT_OK(conn_->ExecuteFormat(
        "SET pg_stat_statements.track = '$0'", pgss_track));
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "SET yb_pg_stat_plans_track = '$0'", qpm_track));

    // Capture a timestamp before execution so ASH queries below only see
    // samples from this run, not leftovers from SetUp or prior runs.
    run_start_ts_ = VERIFY_RESULT(
        conn_->FetchRow<std::string>("SELECT clock_timestamp()::text"));

    RETURN_NOT_OK(conn_->Execute(kOuterQuery));

    // Outer query is always top-level, so PGSS and QPM always track it.
    auto outer_qpm = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_pg_stat_plans WHERE queryid = $0",
        outer_query_id_)));
    SCHECK_EQ(outer_qpm, static_cast<int64_t>(1), IllegalState,
              "Expected exactly one QPM entry for outer query");

    auto outer_ash_match = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history('$0'::timestamptz) ash "
        "JOIN yb_pg_stat_plans qpm ON ash.plan_id = qpm.planid "
        "AND ash.query_id = qpm.queryid "
        "WHERE ash.query_id = $1",
        run_start_ts_, outer_query_id_)));
    SCHECK_GT(outer_ash_match, 0, IllegalState,
              "Expected ASH samples with QPM-valid plan_id for outer query");

    // Stack must be restored correctly after each trigger firing.
    auto distinct_outer_plans = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(DISTINCT plan_id) "
        "FROM yb_active_session_history('$0'::timestamptz) "
        "WHERE query_id = $1 AND plan_id != 0",
        run_start_ts_, outer_query_id_)));
    SCHECK_EQ(distinct_outer_plans, static_cast<int64_t>(1), IllegalState,
              "Expected exactly one distinct plan_id for outer query");

    return Status::OK();
  }

  Result<int64_t> InnerPgssCount() {
    return conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM pg_stat_statements WHERE queryid = $0", inner_query_id_));
  }

  Result<int64_t> InnerQpmCount() {
    return conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_pg_stat_plans WHERE queryid = $0", inner_query_id_));
  }

  Result<int64_t> InnerAshQpmMatch() {
    return conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM "
        "yb_active_session_history('$0'::timestamptz) ash "
        "JOIN yb_pg_stat_plans qpm ON ash.plan_id = qpm.planid "
        "AND ash.query_id = qpm.queryid "
        "WHERE ash.query_id = $1",
        run_start_ts_, inner_query_id_));
  }

  static constexpr auto kOuterQuery = "INSERT INTO trig_outer SELECT k, v FROM trig_data";
  static constexpr int kNumRows = 10000;

  int64_t outer_query_id_;
  int64_t inner_query_id_;
  std::string run_start_ts_;
};

}  // namespace

TEST_F(PgAshTest, NoMemoryLeaks) {
  ASSERT_OK(RunInsertsAndSelects(10s));

  auto conn = ASSERT_RESULT(Connect());
  for (int i = 0; i < 100; i++) {
    auto values = ASSERT_RESULT(conn.FetchRows<std::string>(
        yb::Format("SELECT wait_event FROM yb_active_session_history")));
    SleepFor(10ms);
  }
}

TEST_F(PgAshTest, UniqueRpcRequestId) {
  const int NumKeys = 100;
  ASSERT_OK(conn_->Execute("CREATE TABLE bankaccounts (id INT PRIMARY KEY, balance INT)"));
  ASSERT_OK(conn_->Execute("CREATE INDEX bankaccountsidx ON bankaccounts (id, balance)"));
  for (size_t i = 0; i < NumKeys; ++i) {
    ASSERT_OK(conn_->Execute(Format(
        "INSERT INTO bankaccounts VALUES ($0, $1)", i, i)));
  }
  for (size_t i = 0; i < NumKeys; ++i) {
    ASSERT_OK(conn_->Execute(Format("DELETE FROM bankaccounts WHERE id = $0", i)));
  }
  const std::string query =
      "SELECT count(*) "
      "FROM yb_active_session_history "
      "WHERE rpc_request_id IS NOT NULL "
      "GROUP BY sample_time, rpc_request_id "
      "ORDER BY count DESC "
      "LIMIT 1";
  auto count = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGUint64>(query));
  ASSERT_EQ(count, 1);
}

TEST_F_EX(PgWaitEventAuxTest, NewDatabaseRPCs, PgNewDatabaseWaitEventAux) {
  ASSERT_OK(conn_->Execute("CREATE DATABASE db1"));
  ASSERT_OK(conn_->Execute("ALTER DATABASE db1 RENAME TO db2"));
  ASSERT_OK(conn_->Execute("DROP DATABASE db2"));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, OldDatabaseRPCs, PgOldDatabaseWaitEventAux) {
  ASSERT_OK(conn_->Execute("CREATE DATABASE db1"));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, TableRPCs, PgTableWaitEventAux) {
  ASSERT_OK(conn_->Execute("CREATE TABLE test (k INT, v INT)"));
  ASSERT_OK(conn_->Execute("ALTER TABLE test RENAME COLUMN v TO value"));
  // Needed to check for kIsObjectPartOfXRepl and kTruncateTable
  ASSERT_OK(conn_->Execute("SET yb_enable_alter_table_rewrite = false"));
  ASSERT_OK(conn_->Execute("ALTER TABLE test ADD PRIMARY KEY (k)"));
  ASSERT_OK(conn_->Execute("TRUNCATE TABLE test"));
  ASSERT_OK(conn_->Execute("DROP TABLE test"));
  ASSERT_OK(CheckWaitEventAux());
}

// Disabled in TSAN until #16055 is fixed
TEST_F_EX(PgWaitEventAuxTest, YB_DISABLE_TEST_IN_TSAN(IndexRPCs), PgIndexWaitEventAux) {
  // pg_stat_progress_create_index is node-wide, so it also shows the bootstrap's primary key build.
  ASSERT_OK(WaitForListenNotifyBootstrap());

  ASSERT_OK(conn_->Execute("CREATE TABLE test (k INT, v INT)"));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this]() {
    // This will be stuck until ysql_yb_test_block_index_phase is reset
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE INDEX CONCURRENTLY idx ON test (k)"));
  });

  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    auto rows = VERIFY_RESULT(conn_->FetchRows<std::string>(
        "SELECT phase FROM pg_stat_progress_create_index"));
    return rows.size() == 1 && rows[0] == "backfilling";
  }, 30s, "Wait for index progress"));

  ASSERT_OK(CheckWaitEventAux());

  // Let the index creation finish
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
}

TEST_F_EX(PgWaitEventAuxTest, ReplicationRPCs, PgReplicationWaitEventAux) {
  static const std::string kSlotName = "test_slot";
  auto conn = ASSERT_RESULT(ConnectToDBWithReplication("yugabyte"));
  ASSERT_OK(conn.FetchFormat("CREATE_REPLICATION_SLOT $0 LOGICAL yboutput", kSlotName));
  ASSERT_OK(conn.Fetch("SELECT COUNT(*) FROM pg_get_replication_slots()"));
  ASSERT_OK(conn.ExecuteFormat("DROP_REPLICATION_SLOT $0", kSlotName));
  ASSERT_OK(CheckWaitEventAux());
}


TEST_F_EX(PgWaitEventAuxTest, TablegroupRPCs, PgTablegroupWaitEventAux) {
  static const std::string kTablegroupName = "test";
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLEGROUP $0", kTablegroupName));
  ASSERT_OK(conn_->ExecuteFormat("DROP TABLEGROUP $0", kTablegroupName));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, TablespaceRPCs, PgTablespaceWaitEventAux) {
  static const std::string kTableName = "test_table";
  static const std::string kTablespaceName = "test_tablespace";
  static const std::string kPlacementInfo = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
        {
          "cloud"            : "cloud1",
          "region"           : "datacenter1",
          "zone"             : "rack1",
          "min_num_replicas" : 1
        }
      ]
    }'
  )#";

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT, v INT)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat( "CREATE TABLESPACE $0 WITH (replica_placement = $1)",
      kTablespaceName, kPlacementInfo));
  ASSERT_OK(conn_->ExecuteFormat("ALTER TABLE $0 SET TABLESPACE $1",
      kTableName, kTablespaceName));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, SequenceRPCs, PgSequenceWaitEventAux) {
  static const std::string kSequenceName = "seq";
  ASSERT_OK(conn_->ExecuteFormat("CREATE SEQUENCE $0", kSequenceName));
  ASSERT_OK(conn_->FetchFormat("SELECT nextval('$0')", kSequenceName));
  ASSERT_OK(conn_->ExecuteFormat("ALTER SEQUENCE $0 RESTART WITH 100", kSequenceName));
  ASSERT_OK(conn_->ExecuteFormat("DROP SEQUENCE $0", kSequenceName));
  ASSERT_OK(CheckWaitEventAux());
}


TEST_F_EX(PgWaitEventAuxTest, ProfileRPCs, PgProfileWaitEventAux) {
  static const std::string kRoleName = "test";
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE PROFILE $0 LIMIT FAILED_LOGIN_ATTEMPTS 1", kRoleName));
  ASSERT_OK(conn_->ExecuteFormat("DROP PROFILE $0", kRoleName));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, MiscRPCs, PgMiscWaitEventAux) {
  static const std::string kTableName = "test";

  ASSERT_OK(conn_->Fetch(
      "SELECT COUNT(*) FROM yb_lock_status(NULL, NULL)"));
  ASSERT_OK(conn_->Fetch("SELECT COUNT(*) FROM yb_servers()"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));

  auto table_oid = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGOid>(Format(
      "SELECT oid FROM pg_class WHERE relname = '$0'", kTableName)));
  ASSERT_OK(conn_->FetchFormat("SELECT COUNT(*) FROM pg_table_size($0)",
      table_oid));
  ASSERT_OK(conn_->Fetch("SELECT COUNT(*) FROM yb_local_tablets"));
  ASSERT_OK(conn_->Execute("CREATE EXTENSION yb_ycql_utils"));
  ASSERT_OK(conn_->Fetch("SELECT COUNT(*) FROM ycql_stat_statements"));
  ASSERT_OK(conn_->Fetch("SELECT COUNT(*) FROM yb_servers_metrics"));
  ASSERT_OK(conn_->Fetch("SELECT COUNT(*) FROM yb_database_clones()"));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, ParallelRPCs, PgParallelWaitEventAux) {
  static const std::string kColocatedDB = "cdb";
  static const std::string kTableName = "test";

  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 COLOCATED = TRUE",
      kColocatedDB));
  auto conn = ASSERT_RESULT(ConnectToDB(kColocatedDB));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (generate_series(1, 100))",
      kTableName));

  // Enable parallel queries
  ASSERT_OK(conn.Execute("SET yb_parallel_range_rows to 1"));
  ASSERT_OK(conn.Execute("SET yb_enable_base_scans_cost_model to true"));

  // Encourage use of parallel plans
  ASSERT_OK(conn.Execute("SET parallel_setup_cost = 0"));
  ASSERT_OK(conn.Execute("SET parallel_tuple_cost = 0"));
  ASSERT_OK(conn.Execute("SET yb_parallel_setup_cost_per_relation = 0"));
  ASSERT_OK(conn.FetchFormat("SELECT COUNT(*) FROM $0", kTableName));
  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, YB_DISABLE_TEST_IN_TSAN(TabletSplitRPCs), PgTabletSplitWaitEventAux) {
  static const std::string kTableName = "test";
  static const std::string kIsGetTablePartitionListRPCFound = Format(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE wait_event_aux = '$0'",
      ToString(ash::PggateRPC::kGetTablePartitionList).erase(0, 1));
  static const std::string kSelectQuery = Format("SELECT COUNT(*) FROM $0", kTableName);

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (k INT, v INT, PRIMARY KEY (k ASC))", kTableName));

  auto tablet_id = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT tablet_id FROM yb_local_tablets WHERE table_name = '$0'", kTableName)));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 100) AS i", kTableName));

  ASSERT_OK(cluster_->FlushTabletsOnSingleTServer(0, {tablet_id}));

  // keep running selects until GetTablePartitionList RPC is found
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    RETURN_NOT_OK(conn_->Fetch(kSelectQuery));
    return VERIFY_RESULT(conn_->FetchRow<int64_t>(kIsGetTablePartitionListRPCFound)) > 0;
  }, 30s, "Wait for GetTablePartitionList RPC"));

  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, PgCronRPCs, PgCronWaitEventAux) {
  static constexpr auto kTableName = "test";
  static constexpr auto kCreatePgCronQuery = "CREATE EXTENSION pg_cron";
  const auto kInsertQuery = Format("INSERT INTO $0 VALUES (1)", kTableName);

  ASSERT_OK(conn_->Execute(kCreatePgCronQuery));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn_->FetchFormat("SELECT cron.schedule('job', '1 second', '$0')", kInsertQuery));

  SleepFor(5s * kTimeMultiplier);
  ASSERT_OK(conn_->Execute("DROP EXTENSION pg_cron"));
  ASSERT_OK(conn_->Execute(kCreatePgCronQuery));
  SleepFor(65s * kTimeMultiplier);

  ASSERT_OK(CheckWaitEventAux());
}

TEST_F_EX(PgWaitEventAuxTest, PgCDCServiceRPCs, PgCDCWaitEventAux) {
  static constexpr auto kTableName = "test_table";
  static constexpr auto kSlotName = "test_slot";

  // A slot streams the bootstrap's DDL if it commits after slot creation, and pg_recvlogical then
  // reaches its end position before the walsender check below.
  ASSERT_OK(WaitForListenNotifyBootstrap());

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY)", kTableName));
  auto res = ASSERT_RESULT(conn_->FetchFormat(
      "SELECT * FROM pg_create_logical_replication_slot('$0', 'test_decoding')", kSlotName));

  // Create a new table after slot creation so that UpdatePublicationTableListRPC is called.
  ASSERT_OK(conn_->Execute("CREATE TABLE test_table_2 (k INT PRIMARY KEY)"));

  const auto txn_ddl = ASSERT_RESULT(cluster_->GetFlag(
      pg_ts, "ysql_yb_enable_replication_slot_transactional_ddl")) == "true";
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, txn_ddl]() {
    std::vector<std::string> argv = {
        GetPgToolPath("pg_recvlogical"),
        "--dbname=yugabyte",
        "--username=yugabyte",
        Format("--host=$0", pg_ts->bind_host()),
        Format("--port=$0", pg_ts->ysql_port()),
        Format("--slot=$0", kSlotName),
        // With transactional DDL, DDL records also take LSN values. Therefore, adjust endpos
        // accordingly so that both the commits are streamed.
        Format("--endpos=0/$0", txn_ddl ? "11" : "6"),
        "--file=-",
        "--start"
    };
    ASSERT_OK(Subprocess::Call(argv));
  });

  // wait for the walsender process
  SleepFor(2s * kTimeMultiplier);

  ASSERT_OK(conn_->Fetch("SELECT * FROM pg_stat_get_wal_senders()"));

  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (2)", kTableName));
  ASSERT_OK(conn_->CommitTransaction());

  // wait for UpdateAndPersistLSN RPC to be called
  SleepFor(2s * kTimeMultiplier);

  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (3)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (4)", kTableName));
  ASSERT_OK(conn_->CommitTransaction());

  // wait for DestroyVirtualWALForCDC RPC to be called
  SleepFor(2s * kTimeMultiplier);

  const auto walsender_samples = ASSERT_RESULT(conn_->FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = 11"));
  ASSERT_GT(walsender_samples, 0);

  ASSERT_OK(CheckWaitEventAux());
}

TEST_F(PgAshSingleNode, CheckWaitEventsDescription) {
  const std::string kPgEventsDesc = "Inherited from PostgreSQL.";

  std::unordered_set<std::string> pg_events = {
      "OnCpu_Active",
      "QueryDiagnosticsMain",
      "YbAshMain",
      "YBParallelScanEmpty",
      "YBTxnConflictBackoff",
      "CopyCommandStreamRead",
      "CopyCommandStreamWrite",
      "YbAshCircularBuffer",
      "YbAshMetadata",
      "YbQueryDiagnostics",
      "YbQueryDiagnosticsCircularBuffer",
      "YbTerminatedQueries"};

  std::unordered_set<std::string> yb_events;
  for (const auto& code : ash::WaitStateCodeList()) {
    if (code == ash::WaitStateCode::kYSQLReserved) {
      continue;
    }
    yb_events.insert(ToString(code).erase(0, 1)); // remove 'k' prefix
  }

  auto rows = ASSERT_RESULT((conn_->FetchRows<std::string, std::string>(
      "SELECT wait_event, wait_event_description FROM yb_wait_event_desc")));

  for (const auto& [wait_event, description] : rows) {
    if (pg_events.contains(wait_event)) {
      ASSERT_STR_NOT_CONTAINS(description, kPgEventsDesc);
      pg_events.erase(wait_event);
    } else if (yb_events.contains(wait_event)) {
      yb_events.erase(wait_event);
    } else {
      // deprecated LWLocks from lwlocknames.txt will come up as unassigned,
      // these should not be present in the view
      ASSERT_STR_NOT_CONTAINS(wait_event, "unassigned");
      ASSERT_STR_CONTAINS(description, kPgEventsDesc);
    }
  }

  ASSERT_TRUE(pg_events.empty());
  ASSERT_TRUE(yb_events.empty());
}

TEST_F(PgAshSingleNode, UniqueWaitEvents) {
  const auto rows = ASSERT_RESULT(conn_->FetchRows<std::string>(
    "SELECT wait_event_code  FROM yb_wait_event_desc GROUP BY "
    " wait_event_code HAVING count(*) > 1"));
  ASSERT_EQ(rows.empty(), true);
}

// COPY to or from a file or program should report YB's COPY wait events, not upstream's
// CopyFromRead / CopyToWrite.
TEST_F(PgAshSingleNode, CopyWaitEvents) {
  ASSERT_OK(conn_->Execute("CREATE TABLE copy_t (k INT)"));

  // The program sleeps before producing data, so the backend blocks in fread().
  ASSERT_OK(conn_->Execute("COPY copy_t FROM PROGRAM 'sleep 2; echo 1'"));

  // The program sleeps before reading, so the backend blocks in fwrite() once the pipe is full.
  ASSERT_OK(conn_->Execute(
      "COPY (SELECT repeat('x', 1000) FROM generate_series(1, 1000)) "
      "TO PROGRAM 'sleep 2; cat > /dev/null'"));

  ASSERT_OK(StopAshSampling());

  for (const auto& [yb_event, pg_event] : {
      std::pair{"CopyCommandStreamRead", "CopyFromRead"},
      std::pair{"CopyCommandStreamWrite", "CopyToWrite"}}) {
    const auto yb_samples = ASSERT_RESULT(conn_->FetchRow<PGUint64>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history WHERE wait_event = '$0'",
        yb_event)));
    ASSERT_GT(yb_samples, 0) << yb_event;

    const auto pg_samples = ASSERT_RESULT(conn_->FetchRow<PGUint64>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history WHERE wait_event = '$0'", pg_event)));
    ASSERT_EQ(pg_samples, 0) << pg_event;
  }
}

TEST_F(PgBgWorkersTest, ValidateBgWorkers) {
  static constexpr auto kColocatedDB = "cdb";
  static constexpr auto kTableName = "test";
  static const auto kInsertQuery =
      Format("INSERT INTO $0 VALUES (generate_series(1, 10))", kTableName);
  std::unordered_set<std::string> bg_workers = {
      "pg_cron",
      "pg_cron launcher",
      "parallel worker",
      "yb_query_diagnostics database connection bgworker"};

  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = TRUE", kColocatedDB));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()]() {
    auto conn = ASSERT_RESULT(ConnectToDB(kColocatedDB));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
    ASSERT_OK(conn.Execute(kInsertQuery));
    // Encourage use of parallel plans
    ASSERT_OK(conn.Execute("SET yb_parallel_range_rows to 1"));
    ASSERT_OK(conn.Execute("SET yb_enable_base_scans_cost_model to true"));
    ASSERT_OK(conn.Execute("SET parallel_setup_cost = 0"));
    ASSERT_OK(conn.Execute("SET parallel_tuple_cost = 0"));
    ASSERT_OK(conn.Execute("SET yb_parallel_setup_cost_per_relation = 0"));
    // The test waits for a parallel worker.  The table is one parallel range, and the planner
    // does not divide the cost of scanning one range among the workers, so the cost settings
    // above do not get a parallel plan.  Make the planner take the parallel plan.
    ASSERT_OK(conn.Execute("SET yb_test_force_parallel to prefer"));

    while (!stop) {
      ASSERT_OK(conn.FetchFormat("SELECT * FROM $0", kTableName));
      SleepFor(100ms * kTimeMultiplier);
    }
  });

  ASSERT_OK(conn_->Execute("CREATE EXTENSION pg_cron"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn_->FetchFormat("SELECT cron.schedule('job', '1 second', '$0')",
      "SELECT pg_sleep(1000)"));

  // start query diagnostics
  ASSERT_OK(conn_->Execute(kInsertQuery));
  const auto cur_dbid = ASSERT_RESULT(conn_->FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));
  const auto insert_query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO $0%' "
      "AND dbid = $1", kTableName, cur_dbid)));
  ASSERT_OK(conn_->FetchFormat(
      "SELECT yb_query_diagnostics(query_id => $0, diagnostics_interval_sec => 10)",
      insert_query_id));

  for (int iterations = 0; iterations < 100; ++iterations) {
    ASSERT_OK(conn_->Execute(kInsertQuery));
  }

  std::set<std::pair<int32_t, std::string>> pid_with_backend_type;

  ASSERT_OK(WaitFor([this, &pid_with_backend_type, &bg_workers]() -> Result<bool> {
    auto rows = VERIFY_RESULT((conn_->FetchRows<int32_t, std::string>(
        "SELECT pid, backend_type FROM pg_stat_activity WHERE backend_type IS NOT NULL")));
    for (const auto& [pid, backend_type] : rows) {
      if (bg_workers.contains(backend_type)) {
        pid_with_backend_type.insert(std::make_pair(pid, backend_type));
        bg_workers.erase(backend_type);
      }
    }
    return bg_workers.empty();
  }, 30s, "Wait for pg bg workers",
      MonoDelta::FromMilliseconds(kSamplingIntervalMs), 1,
      MonoDelta::FromMilliseconds(kSamplingIntervalMs)));

  for (const auto& [pid, backend_type] : pid_with_backend_type) {
    auto pid_count = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history WHERE pid = $0", pid)));
    ASSERT_GE(pid_count, 1);
  }
}

TEST_F(PgBgWorkersTest, ValidateIdleWaitEventsNotPresent) {
  std::unordered_set<std::string> pg_idle_wait_events = {
      "Extension",
      "QueryDiagnosticsMain"};

  // start pg cron launcher process
  ASSERT_OK(conn_->Execute("CREATE EXTENSION pg_cron"));

  // Let the ASH collector collect some wait events
  SleepFor(1min);

  const auto wait_events = ASSERT_RESULT(conn_->FetchRows<std::string>(
      "SELECT DISTINCT(wait_event) FROM yb_active_session_history"));

  for (const auto& wait_event : wait_events) {
    ASSERT_EQ(pg_idle_wait_events.contains(wait_event), false);
  }
}

TEST_F(PgBgWorkersTest, TestBgWorkersQueryId) {
  constexpr auto kDefaultQueryId = 5;
  constexpr auto kBgWorkerQueryId = 7;
  constexpr auto kTableName = "test_table";
  const auto insert_query = Format(
      "INSERT INTO $0 VALUES (1)", kTableName);

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn_->Execute(insert_query));

  const auto queryid = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT%'"));

  // start the query diagnostics worker for a random query id
  ASSERT_OK(conn_->FetchFormat(
      "SELECT yb_query_diagnostics(query_id => $0, "
      "diagnostics_interval_sec => 10)", queryid));

  // keep executing insert query
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag(), &insert_query]() {
    auto conn = ASSERT_RESULT(Connect());
    while (!stop) {
      ASSERT_OK(conn.Execute(insert_query));
      SleepFor(30ms);
    }
  });

  int pid = 0;

  ASSERT_OK(WaitFor([this, &pid]() -> Result<bool> {
    auto rows = VERIFY_RESULT((conn_->FetchRows<int32_t>(
        "SELECT pid FROM pg_stat_activity WHERE backend_type = "
        "'yb_query_diagnostics database connection bgworker'")));
    if (!rows.empty()) {
      pid = rows[0];
      return true;
    }
    return false;
  }, 30s, "Wait for query diagnostics bg worker"));

  ASSERT_NE(pid, 0);

  // wait for ASH samples
  SleepFor(10s);

  constexpr auto kQueryString =
      "SELECT COUNT(*) FROM yb_active_session_history WHERE "
      "pid = $0 AND query_id = $1";

  const auto default_query_id_cnt = ASSERT_RESULT(
      conn_->FetchRow<int64_t>(Format(kQueryString, pid, kDefaultQueryId)));

  ASSERT_EQ(default_query_id_cnt, 0);

  const auto bgworker_query_id_cnt = ASSERT_RESULT(
      conn_->FetchRow<int64_t>(Format(kQueryString, pid, kBgWorkerQueryId)));

  ASSERT_GE(bgworker_query_id_cnt, 1);
}

TEST_F(PgAshTest, TestTServerMetadataSerializer) {
  static constexpr auto kTableName = "test_table";

  LOG_WITH_FUNC(INFO) << "create table";
  ASSERT_OK(conn_->Execute(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName)));
  LOG_WITH_FUNC(INFO) << "insert";
  ASSERT_OK(conn_->Execute(Format("INSERT INTO $0 SELECT i, i FROM generate_series($1, $2) AS i",
      kTableName, 1, (kIsDebug ? 100000 : 10000000))));

  auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO%'"));

  // Test that each tserver has the query id in ASH samples
  for (auto* ts : cluster_->tserver_daemons()) {
    auto conn = ASSERT_RESULT(ConnectToTs(*ts));
    LOG_WITH_FUNC(INFO) << "query " << ts->uuid();
    const auto count = ASSERT_RESULT((conn.FetchRow<int64_t>(
        Format("SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = $0", query_id))));
    ASSERT_GT(count, 0);
  }
  LOG_WITH_FUNC(INFO) << "done";
}

TEST_F(PgAshMinRunningHybridTimeTest, TestMinRunningHybridTimeWaitEventHasTabletId) {
  static constexpr auto kTableName = "min_running_ash_test";

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));

  const auto tablet_id = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT tablet_id FROM yb_local_tablets WHERE table_name = '$0'", kTableName)));

  ASSERT_OK(conn_->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET v = 2 WHERE k = 1", kTableName));

  TestThreadHolder index_backfill_thread;
  index_backfill_thread.AddThreadFunctor([this] {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE INDEX idx_min_running_ash_test ON min_running_ash_test (v)"));
  });

  const auto min_running_query_id =
      std::to_underlying(ash::FixedQueryId::kQueryIdForMinRunningHybridTime);
  const auto ash_query = Format(
      "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE query_id = $0 "
      "AND wait_event = 'TransactionStatusCache_DoGetCommitData' "
      "AND wait_event_component = 'TServer' "
      "AND wait_event_aux = SUBSTRING('$1', 1, 15)",
      min_running_query_id, tablet_id);

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(conn_->FetchRow<int64_t>(ash_query)) > 0;
  }, 30s * kTimeMultiplier, "wait for MinRunningHybridTime ASH sample"));

  ASSERT_OK(conn_->RollbackTransaction());
}

TEST_F(PgAshMasterMetadataSerializerTest, TestMasterMetadataSerializer) {
  static constexpr auto kTableName = "test_table";

  ASSERT_OK(conn_->Execute(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName)));
  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->Execute(Format("LOCK TABLE $0 IN ACCESS SHARE MODE", kTableName)));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this]() {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
    // this gets routed from master to tserver
    ASSERT_OK(conn.Execute(Format("LOCK TABLE $0 IN ACCESS EXCLUSIVE MODE", kTableName)));
    ASSERT_OK(conn.CommitTransaction());
  });

  SleepFor(1s * kTimeMultiplier);
  ASSERT_OK(conn_->CommitTransaction());

  auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE '%EXCLUSIVE MODE'"));

  const auto count = ASSERT_RESULT((conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = $0 "
      "AND wait_event_component = 'TServer'",
      query_id))));

  ASSERT_GT(count, 0);
}

TEST_F(PgAshTest, TestIndexBackfillWaitEvent) {
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_slowdown_backfill_by_ms", "100"));
  ASSERT_OK(cluster_->SetFlagOnTServers("num_concurrent_backfills_allowed", "1"));

  static constexpr auto kTableName = "backfill_test";

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (k INT PRIMARY KEY, v INT) split into 6 tablets", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 10000) AS i", kTableName));

  // Inject latency on write-apply after loading data so that the BACKFILL INDEX writes to the
  // index tablet are slow enough for the ASH sampler to capture tserver-side samples.
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_tablet_inject_latency_on_apply_write_txn_ms", "100"));

  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX idx_$0 ON $0 (v)", kTableName));

  // Wait for ASH samples to be collected
  SleepFor(2s * kTimeMultiplier);

  const auto backfill_samples_with_queryid = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE "
      "wait_event IN ('BackfillIndex_WaitForAFreeSlot', 'BackfillIndex_WaitToBackfillTablet')")));
  ASSERT_GT(backfill_samples_with_queryid, 0) <<
      "No ASH index backfill samples found";

  // Verify that there are ASH samples with the index backfill event and query id as 0
  const auto backfill_samples_with_no_queryid = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = 0 AND "
      "wait_event IN ('BackfillIndex_WaitForAFreeSlot', 'BackfillIndex_WaitToBackfillTablet')")));
  ASSERT_EQ(backfill_samples_with_no_queryid, 0) <<
      "ASH index backfill samples with query_id 0 found";

  // Verify that the "BACKFILL INDEX ..." SQL statements also have tserver-side ASH samples.
  const auto tserver_samples_for_backfill = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE wait_event_component = 'TServer' AND query_id IN "
      "(SELECT queryid FROM pg_stat_statements WHERE query LIKE 'BACKFILL INDEX%')")));
  ASSERT_GT(tserver_samples_for_backfill, 0) <<
      "No tserver ASH samples found for BACKFILL INDEX statement";
}

TEST_F(PgAshTest, TestUserIdConsistency) {
  // Test: Check current userid and verify it matches between ASH and pg_user
  static constexpr auto kTableName = "a";

  // Create a table and insert data to generate ASH samples (following the blueprint)
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (generate_series(1, 100000))",
                                 kTableName));

  // Get current user ID from pg_authid (pg_user is a view on pg_authid)
  auto current_user_id = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGOid>(
      "SELECT oid FROM pg_authid WHERE rolname = current_user"));

  // Query ASH to get distinct user IDs
  auto user_ids = ASSERT_RESULT((conn_->FetchRows<pgwrapper::PGOid>(
      "SELECT DISTINCT ysql_userid FROM yb_active_session_history "
      "WHERE sample_time >= current_timestamp - interval '5 minutes' "
      "ORDER BY ysql_userid")));

  // Verify that we have some ASH samples
  ASSERT_GT(user_ids.size(), 0) << "No ASH samples found";

  // Verify that all user IDs in ASH match the current user ID
  const auto non_zero_user_id = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGOid>(
      "SELECT DISTINCT ysql_userid FROM yb_active_session_history "
      "WHERE sample_time >= current_timestamp - interval '5 minutes' "
      "AND ysql_userid != 0 ORDER BY ysql_userid"));

  ASSERT_EQ(non_zero_user_id, current_user_id)
      << "User ID in ASH does not match current user ID";
}


TEST_F(PgAshTest, TestUserIdChangeReflectedInAsh) {
  const std::string kUser1 = "ash_user1";

  ASSERT_OK(conn_->ExecuteFormat("CREATE ROLE $0", kUser1));

  const auto orig_user_oid = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGOid>(
      "SELECT oid FROM pg_authid WHERE rolname = current_user"));
  const auto user1_oid = ASSERT_RESULT(conn_->FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_authid WHERE rolname = '$0'", kUser1)));

  const std::string sleep_query = "SELECT pg_sleep(1)";

  ASSERT_OK(conn_->Fetch(sleep_query));
  const std::string ash_count_query =
      "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE ysql_userid = $0 AND sample_time >= current_timestamp - interval '5 minutes'";

  const auto orig_user_ash_count = ASSERT_RESULT(
      conn_->FetchRow<int64_t>(Format(ash_count_query, orig_user_oid)));
  ASSERT_GT(orig_user_ash_count, 0);

  ASSERT_OK(conn_->ExecuteFormat("SET SESSION AUTHORIZATION $0", kUser1));
  ASSERT_OK(conn_->Fetch(sleep_query));
  const auto user1_ash_count = ASSERT_RESULT(
      conn_->FetchRow<int64_t>(Format(ash_count_query, user1_oid)));
  ASSERT_GT(user1_ash_count, 0);

  ASSERT_OK(conn_->Execute("RESET SESSION AUTHORIZATION"));
  ASSERT_OK(conn_->Fetch(sleep_query));
  const auto orig_user_ash_count_after_reset = ASSERT_RESULT(
      conn_->FetchRow<int64_t>(Format(ash_count_query, orig_user_oid)));
  ASSERT_GT(orig_user_ash_count_after_reset, 0);
}

TEST_F(PgAshSingleNode, TestDmlPlanIdNonZero) {
  static constexpr auto kTableName = "plan_id_dml_test";
  const auto kRowCount = 100000;

  ASSERT_OK(conn_->Execute("SET yb_pg_stat_plans_track = 'top'"));
  ASSERT_OK(conn_->Execute("CREATE TABLE dml_src (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO dml_src SELECT i, i FROM generate_series(1, $0) AS i", kRowCount));

  // All tested DMLs scan real tables (not function scans like generate_series),
  // so QPM generates method hints and stores their plans.
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT k, v FROM dml_src", kTableName));

  ASSERT_OK(conn_->FetchFormat(
      "SELECT * FROM $0 WHERE k BETWEEN 1 AND $1", kTableName, kRowCount));

  ASSERT_OK(conn_->ExecuteFormat(
      "UPDATE $0 SET v = v + 1 WHERE k BETWEEN 1 AND $1", kTableName, kRowCount));

  ASSERT_OK(conn_->ExecuteFormat(
      "DELETE FROM $0 WHERE k BETWEEN 1 AND $1", kTableName, kRowCount));

  auto verify_plan_id = [&](const std::string& query_pattern) -> Status {
    auto query_id = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT queryid FROM pg_stat_statements WHERE query LIKE '$0'", query_pattern)));

    auto total_samples = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = $0", query_id)));
    SCHECK_GT(total_samples, 0, IllegalState,
              Format("No ASH samples for: $0", query_pattern));

    auto valid_plan_count = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history ash "
        "JOIN yb_pg_stat_plans qpm ON ash.plan_id = qpm.planid AND ash.query_id = qpm.queryid "
        "WHERE ash.query_id = $0",
        query_id)));
    SCHECK_GT(valid_plan_count, 0, IllegalState,
              Format("No ASH samples with a QPM-valid plan_id for: $0", query_pattern));

    return Status::OK();
  };

  ASSERT_OK(verify_plan_id("INSERT INTO plan_id_dml_test%"));
  ASSERT_OK(verify_plan_id("SELECT%plan_id_dml_test%"));
  ASSERT_OK(verify_plan_id("UPDATE plan_id_dml_test%"));
  ASSERT_OK(verify_plan_id("DELETE FROM plan_id_dml_test%"));
}

TEST_F(PgAshSingleNode, TestPlanIdZeroWhenQpmOff) {
  static constexpr auto kTableName = "plan_id_qpm_off_test";

  ASSERT_OK(conn_->Execute("SET yb_pg_stat_plans_track = 'none'"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series($1, $2) AS i",
      kTableName, 1, 100000));

  auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO $0%'",
      kTableName)));

  auto total_samples = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history WHERE query_id = $0", query_id)));
  ASSERT_GT(total_samples, 0);

  // With QPM off, plan_id must be 0 for all samples of this query.
  auto nonzero_plan_id_count = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE query_id = $0 AND plan_id != 0", query_id)));
  ASSERT_EQ(nonzero_plan_id_count, 0);
}

TEST_F(PgAshSingleNode, TestPlanIdExistsInStatPlans) {
  ASSERT_OK(conn_->Execute("SET yb_pg_stat_plans_track = 'top'"));
  ASSERT_OK(conn_->Execute("CREATE TABLE t1 (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn_->Execute("CREATE TABLE t2 (k INT PRIMARY KEY, v INT)"));

  // Use enough rows so the JOIN query runs long enough to be sampled by ASH.
  const auto num_rows = 100000;
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO t1 SELECT i, i FROM generate_series(1, $0) i", num_rows));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO t2 SELECT i, i FROM generate_series(1, $0) i", num_rows));

  ASSERT_OK(conn_->Fetch("SELECT * FROM t1 JOIN t2 ON t1.k = t2.k WHERE t1.v > 500"));

  auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'SELECT%t1 JOIN t2%'"));

  // Verify ASH has plan_ids for this query and that they match QPM.
  auto ash_plan_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT DISTINCT plan_id FROM yb_active_session_history "
      "WHERE query_id = $0 AND plan_id != 0", query_id)));
  auto qpm_plan_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT planid FROM yb_pg_stat_plans WHERE queryid = $0", query_id)));
  ASSERT_EQ(ash_plan_id, qpm_plan_id)
      << "ASH plan_id " << ash_plan_id << " should match QPM planid " << qpm_plan_id;
}

TEST_F(PgAshSingleNode, TestDifferentPlansHaveDifferentPlanIds) {
  ASSERT_OK(conn_->Execute("SET yb_pg_stat_plans_track = 'top'"));
  ASSERT_OK(conn_->Execute("CREATE TABLE plan_test (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn_->Execute("CREATE INDEX plan_test_v_idx ON plan_test (v)"));

  const auto num_rows = 100000;
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO plan_test SELECT i, i FROM generate_series(1, $0) i", num_rows));

  // Query 1: Force index scan.
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_OK(conn_->FetchRow<int64_t>(
      "SELECT count(*) FROM plan_test WHERE v < 100000"));

  // Query 2: Force seq scan.
  ASSERT_OK(conn_->Execute("SET enable_seqscan = on"));
  ASSERT_OK(conn_->Execute("SET enable_indexscan = off"));
  ASSERT_OK(conn_->Execute("SET enable_bitmapscan = off"));
  ASSERT_OK(conn_->FetchRow<int64_t>(
      "SELECT count(*) FROM plan_test WHERE v < 100000"));

  auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements "
      "WHERE query LIKE 'SELECT count(%)%plan_test WHERE%'"));

  auto distinct_plan_ids = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(DISTINCT plan_id) FROM yb_active_session_history "
      "WHERE query_id = $0 AND plan_id != 0", query_id)));
  ASSERT_EQ(distinct_plan_ids, 2);
}

// Exercises all four (pgss_track, qpm_track) combinations for nested queries
// fired via a trigger:
//   (all, all) - both PGSS and QPM track the inner query; ASH plan_ids match QPM.
//   (top, all) - PGSS skips (nested), QPM tracks independently; no ASH match.
//   (all, top) - PGSS tracks, QPM skips (nested level > 0).
//   (top, top) - both skip the inner query.
TEST_F(PgAshNestedQueryTracking, TestNestedQueryTrackingConfigs) {
  // Outer query_id/plan_id validation is done inside ResetAndRun().
  // Here we only assert on the inner query behavior per config.
  // QPM counts use ASSERT_GE because yb_pg_stat_plans tracks (queryid, planid)
  // pairs and the inner query may produce more than one plan across 1000 trigger
  // firings (see InnerQpmCount()).

  // pgss=all, qpm=all: full tracking.
  ASSERT_OK(ResetAndRun("all"sv, "all"sv));
  ASSERT_EQ(ASSERT_RESULT(InnerPgssCount()), 1);
  ASSERT_GE(ASSERT_RESULT(InnerQpmCount()), 1);
  ASSERT_GE(ASSERT_RESULT(InnerAshQpmMatch()), 1);

  // pgss=top, qpm=all: PGSS skips nested, QPM tracks independently.
  ASSERT_OK(ResetAndRun("top"sv, "all"sv));
  ASSERT_EQ(ASSERT_RESULT(InnerPgssCount()), 0);
  ASSERT_GE(ASSERT_RESULT(InnerQpmCount()), 1);
  ASSERT_EQ(ASSERT_RESULT(InnerAshQpmMatch()), 0);

  // pgss=all, qpm=top: PGSS tracks, QPM skips (nested level > 0).
  ASSERT_OK(ResetAndRun("all"sv, "top"sv));
  ASSERT_EQ(ASSERT_RESULT(InnerPgssCount()), 1);
  ASSERT_EQ(ASSERT_RESULT(InnerQpmCount()), 0);
  ASSERT_EQ(ASSERT_RESULT(InnerAshQpmMatch()), 0);

  // pgss=top, qpm=top: both skip the inner query.
  ASSERT_OK(ResetAndRun("top"sv, "top"sv));
  ASSERT_EQ(ASSERT_RESULT(InnerPgssCount()), 0);
  ASSERT_EQ(ASSERT_RESULT(InnerQpmCount()), 0);
  ASSERT_EQ(ASSERT_RESULT(InnerAshQpmMatch()), 0);
}

// Template test class for transaction wait events - parameterized by wait code
template <ash::WaitStateCode WaitEvent>
class PgTransactionWaitEventTest : public PgAshSingleNode {
 public:
  void SetUp() override {
    PgAshSingleNode::SetUp();
    ASSERT_OK(conn_->Execute("CREATE TABLE test_table (k INT PRIMARY KEY, v INT)"));
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Sleep for 2 * kSamplingIntervalMs to ensure ASH captures the wait events
    options->extra_tserver_flags.push_back(Format("--TEST_yb_ash_sleep_at_wait_state_ms=$0",
        2 * kTimeMultiplier * kSamplingIntervalMs));
    // Set the specific wait code to sleep at
    options->extra_tserver_flags.push_back(Format("--TEST_yb_ash_wait_code_to_sleep_at=$0",
        std::to_underlying(WaitEvent)));
    PgAshSingleNode::UpdateMiniClusterOptions(options);
  }

 protected:
  static constexpr const char* kTableName = "test_table";

  // Verify that the specified wait event is captured in ASH
  Status VerifyWaitEventInASH(const std::string& wait_event_name) {
    const auto count = VERIFY_RESULT(
        conn_->FetchRow<PGUint64>(
            Format("SELECT COUNT(*) FROM yb_active_session_history "
                   "WHERE wait_event = '$0' "
                   "AND sample_time >= current_timestamp - interval '5 minutes'",
                   wait_event_name)));
    SCHECK_GT(count, 0, IllegalState, Format("$0 wait event not found in ASH", wait_event_name));
    return Status::OK();
  }
};

using PgTransactionCommitTest =
    PgTransactionWaitEventTest<ash::WaitStateCode::kTransactionCommit>;
using PgTransactionTerminateTest =
    PgTransactionWaitEventTest<ash::WaitStateCode::kTransactionTerminate>;
using PgTransactionRollbackToSavepointTest =
    PgTransactionWaitEventTest<ash::WaitStateCode::kTransactionRollbackToSavepoint>;
using PgTransactionCancelTest =
    PgTransactionWaitEventTest<ash::WaitStateCode::kTransactionCancel>;

TEST_F(PgTransactionCommitTest, TestTransactionCommit) {
  // Transaction Commit - Start transaction and commit
  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->CommitTransaction());
  // Verify that transaction commit wait event is captured
  ASSERT_OK(VerifyWaitEventInASH("TransactionCommit"));
}

TEST_F(PgTransactionTerminateTest, TestTransactionTerminate) {
  // Transaction Terminate (Rollback) - Start transaction and rollback
  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (2, 2)", kTableName));
  ASSERT_OK(conn_->RollbackTransaction());
  // Verify that transaction terminate wait event is captured
  ASSERT_OK(VerifyWaitEventInASH("TransactionTerminate"));
}

TEST_F(PgTransactionRollbackToSavepointTest, TestTransactionRollbackToSavepoint) {
  constexpr auto kSavepointName = "test_savepoint";
  // Transaction RollbackToSavepoint - Create savepoint and rollback
  ASSERT_OK(conn_->StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (3, 3)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("SAVEPOINT $0", kSavepointName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (4, 4)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("ROLLBACK TO SAVEPOINT $0", kSavepointName));
  ASSERT_OK(conn_->CommitTransaction());
  // Verify that rollbacktosavepoint wait event is captured
  ASSERT_OK(VerifyWaitEventInASH("TransactionRollbackToSavepoint"));
}

TEST_F(PgTransactionCancelTest, TestTransactionCancel) {
  // Transaction Cancel - Call yb_cancel_transaction with a dummy transaction ID
  ASSERT_OK(conn_->Fetch(
      "SELECT yb_cancel_transaction('aaaaaaaa-0000-4000-8000-000000000000'::uuid)"));
  // Verify that cancel wait event is captured
  ASSERT_OK(VerifyWaitEventInASH("TransactionCancel"));
}

TEST_F(YbAshV2Test, TestStartTimeGreaterThanEndTime) {
  ASSERT_NOK(conn_->Fetch("SELECT * FROM yb_active_session_history("
      "current_timestamp + interval '1 minute', current_timestamp)"));
}

TEST_F(YbAshV2Test, TestRowsAreInAscendingOrderOfSampleTime) {
  ASSERT_OK(RunInsertsAndSelects(kWorkloadRunningTimeSecs * 1s));

  const auto rows_in_ascending_order = [this](const std::string&& query) -> Status {
    auto rows = VERIFY_RESULT(conn_->FetchRows<MonoDelta>(query));
    SCHECK_GT(rows.size(), 0, IllegalState, Format("No rows found for query: $0", query));
    for (size_t i = 1; i < rows.size(); ++i) {
      SCHECK_GE(rows[i], rows[i - 1], IllegalState, Format(
          "Rows are not in ascending order for query: $0", query));
    }
    return Status::OK();
  };

  ASSERT_OK(rows_in_ascending_order(Format(
      "SELECT sample_time FROM yb_active_session_history("
      "current_timestamp - interval '$0 seconds', current_timestamp)",
      kWorkloadRunningTimeSecs)));

  ASSERT_OK(rows_in_ascending_order(
      "SELECT sample_time FROM yb_active_session_history"));
}

TEST_F(YbAshV2Test, TestStartTimeIsInclusive) {
  ASSERT_OK(RunInsertsAndSelects(kWorkloadRunningTimeSecs * 1s));
  ASSERT_OK(StopAshSampling());

  auto min_time_str = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT MIN(sample_time)::text FROM yb_active_session_history()")));

  auto also_min_time_str = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT MIN(sample_time)::text FROM yb_active_session_history('$0')",
      min_time_str)));

  ASSERT_EQ(min_time_str, also_min_time_str);
}

TEST_F(YbAshV2Test, TestEndTimeIsExclusive) {
  ASSERT_OK(RunInsertsAndSelects(kWorkloadRunningTimeSecs * 1s));
  ASSERT_OK(StopAshSampling());

  auto max_time_str = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT MAX(sample_time)::text FROM yb_active_session_history()")));

  auto next_max_time_str = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT MAX(sample_time)::text FROM yb_active_session_history(NULL, '$0')",
      max_time_str)));

  ASSERT_GT(max_time_str, next_max_time_str);
}

INSTANTIATE_TEST_SUITE_P(
    , YbAshV2TestWithCircularBufferSize,
    ::testing::Values(
        1, // 1 KiB, so that the buffer wraps around
        16 * 1024 // 16 MiB, so that the buffer doesn't wrap around
    ));

TEST_P(YbAshV2TestWithCircularBufferSize, TestYbAshFunctionAndViewReturnSameSamples) {
  ASSERT_OK(RunInsertsAndSelects(kWorkloadRunningTimeSecs * 1s));
  // so that we don't get additional samples between the ASH queries
  ASSERT_OK(StopAshSampling());

  auto start_time = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT (current_timestamp - interval '$0 seconds')::text",
      kWorkloadRunningTimeSecs)));

  auto end_time = ASSERT_RESULT(conn_->FetchRow<std::string>(
      "SELECT current_timestamp::text"));

  const auto samples_are_equivalent = [this](
      const std::vector<std::string>& queries) -> Status {
    auto prev_rows = VERIFY_RESULT((conn_->FetchRows<MonoDelta, int64_t>(queries[0])));
    SCHECK_EQ(!prev_rows.empty(), true, IllegalState, Format(
        "No samples found for query: $0", queries[0]));
    for (size_t i = 1; i < queries.size(); ++i) {
      auto rows = VERIFY_RESULT((conn_->FetchRows<MonoDelta, int64_t>(queries[i])));
      SCHECK_EQ(prev_rows, rows, IllegalState, Format(
          "Rows are not equal for queries: $0 and $1", queries[i - 1], queries[i]));
      std::swap(rows, prev_rows);
    }
    return Status::OK();
  };

  constexpr auto kView = "yb_active_session_history";

  ASSERT_OK(samples_are_equivalent({
      Format("SELECT sample_time, query_id FROM $0", kView),
      Format("SELECT sample_time, query_id FROM $0()", kView),
      Format("SELECT sample_time, query_id FROM $0(NULL)", kView),
      Format("SELECT sample_time, query_id FROM $0(end_time => NULL)", kView),
      Format("SELECT sample_time, query_id FROM $0(NULL, NULL)", kView)}));

  ASSERT_OK(samples_are_equivalent({
      Format("SELECT sample_time, query_id FROM $0 WHERE sample_time >= '$1'",
             kView, start_time),
      Format("SELECT sample_time, query_id FROM $0('$1')",
             kView, start_time),
      Format("SELECT sample_time, query_id FROM $0('$1', NULL)",
             kView, start_time)}));

  ASSERT_OK(samples_are_equivalent({
      Format("SELECT sample_time, query_id FROM $0 WHERE sample_time < '$1'",
             kView, end_time),
      Format("SELECT sample_time, query_id FROM $0(end_time => '$1')",
             kView, end_time),
      Format("SELECT sample_time, query_id FROM $0(NULL, '$1')",
             kView, end_time)}));

  ASSERT_OK(samples_are_equivalent({
      Format("SELECT sample_time, query_id FROM $0 WHERE sample_time >= '$1' "
             "AND sample_time < '$2'", kView, start_time, end_time),
      Format("SELECT sample_time, query_id FROM $0('$1', '$2')",
             kView, start_time, end_time)}));
}

TEST_P(YbAshV2TestWithCircularBufferSize, TestTimeBoundsBetweenSamples) {
  constexpr auto kView = "yb_active_session_history";
  // A single sleeping session gives one sample per sampling round, so with the 1 KiB buffer
  // there is a time gap between the last slot and slot 0.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT pg_sleep(2)"));
  ASSERT_OK(StopAshSampling());

  // Bounds: every sample time, every midpoint between consecutive sample times, one point on
  // each side of the buffer's time range, and times at and before 2000-01-01, where
  // timestamptz is 0. The view filtered on sample_time is the expected result.
  const auto [num_sample_times, bad_start_bounds, bad_end_bounds, bad_empty_ranges] =
      ASSERT_RESULT((conn_->FetchRow<int64_t, int64_t, int64_t, int64_t>(Format(R"#(
          WITH times AS (SELECT DISTINCT sample_time AS ts FROM $0),
               bounds AS (SELECT ts FROM times
                          UNION
                          SELECT ts + (LEAD(ts) OVER (ORDER BY ts) - ts) / 2 FROM times
                          UNION
                          SELECT MIN(ts) - INTERVAL '1 ms' FROM times
                          UNION
                          SELECT MAX(ts) + INTERVAL '1 ms' FROM times
                          UNION
                          SELECT '2000-01-01 00:00:00+00'
                          UNION
                          SELECT '1999-12-31 00:00:00+00'),
               results AS (
                 SELECT
                   ARRAY(SELECT sample_time FROM $0 WHERE sample_time >= b.ts ORDER BY 1)
                     = ARRAY(SELECT sample_time FROM $0(b.ts) ORDER BY 1) AS start_ok,
                   ARRAY(SELECT sample_time FROM $0 WHERE sample_time < b.ts ORDER BY 1)
                     = ARRAY(SELECT sample_time FROM $0(NULL, b.ts) ORDER BY 1) AS end_ok,
                   (SELECT COUNT(*) FROM $0(b.ts, b.ts)) = 0 AS empty_ok
                 FROM bounds b WHERE b.ts IS NOT NULL)
          SELECT (SELECT COUNT(*) FROM times),
                 COUNT(*) FILTER (WHERE NOT start_ok),
                 COUNT(*) FILTER (WHERE NOT end_ok),
                 COUNT(*) FILTER (WHERE NOT empty_ok)
          FROM results
      )#", kView))));
  // At least one gap between samples, or the checks below compare empty results.
  ASSERT_GE(num_sample_times, 2);
  EXPECT_EQ(bad_start_bounds, 0);
  EXPECT_EQ(bad_end_bounds, 0);
  EXPECT_EQ(bad_empty_ranges, 0);
}

// Regression test: ASH samples for ConflictResolution_WaitOnConflictingTxns must carry the user's
// query_id across wait-queue refresh retries. The wait queue refreshes a stalled waiter every
// refresh_waiter_timeout_ms; the waiter's Write RPC times out and is re-sent by RpcRetrier on a
// reactor thread. AsyncRpc::SendRpc re-adopts the caller's wait state so the new
// LocalYBInboundCall's CallStateListener::UpdateInfo can copy the user's query_id from
// CurrentWaitState() (rpc_wait_state.cc, is_local_call branch). Without that re-adopt, every
// refresh creates a fresh wait state with query_id=0 and ASH attributes the conflict-wait time to
// no query.
TEST_F_EX(PgAshTest, ConflictWaitPropagatesQueryIdAcrossRefresh, PgWaitOnConflictAshTest) {
  ASSERT_OK(conn_->Execute("CREATE TABLE toto (id INT)"));
  ASSERT_OK(conn_->Execute("INSERT INTO toto VALUES (1)"));

  // Session 1: hold the row's intent lock open in a transaction.
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("UPDATE toto SET id = 2"));

  // Session 2: conflicting UPDATE that will wait in the conflict wait queue.
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  TestThreadHolder thread_holder;
  Status update_status;
  thread_holder.AddThreadFunctor([&conn2, &update_status] {
    update_status = conn2.Execute("UPDATE toto SET id = 3");
  });

  // Span multiple refresh_waiter_timeout_ms intervals so the buggy retry path fires several
  // times.
  SleepFor(1s);

  // Release session 1 so session 2 unblocks.
  ASSERT_OK(conn1.Execute("COMMIT"));
  thread_holder.JoinAll();
  ASSERT_OK(update_status);

  const auto ash_query =  "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE wait_event = 'ConflictResolution_WaitOnConflictingTxns'";

  // Confirm the conflict-wait path was actually exercised.
  const auto total_conflict_samples = ASSERT_RESULT(conn_->FetchRow<int64_t>(ash_query));

  ASSERT_GT(total_conflict_samples, 0)
      << "ASH did not record any ConflictResolution_WaitOnConflictingTxns samples; the "
      << "conflict-wait path was not exercised.";

  // No sample for this wait event should have query_id=0; every one should carry the UPDATE's
  // query_id.
  const auto zero_query_id_samples = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "$0 AND query_id = 0", ash_query)));

  ASSERT_EQ(zero_query_id_samples, 0)
      << "Found " << zero_query_id_samples << "ConflictResolution_WaitOnConflictingTxns "
      << "samples with query_id=0. Wait-queue refresh retries are dropping the user's wait "
      << "state when AsyncRpc::SendRpc runs on the reactor thread.";
}

// Verifies that a YSQL vector index (pgvector / ybhnsw) search shows up in ASH as the
// VectorIndex_Search wait event, attributed to the originating query. The search runs under a
// tserver Read RPC, so the sample carries the query's query_id and is not filtered by the sampler.
TEST_F_EX(PgAshTest, VectorIndexSearch, PgAshVectorIndexTest) {
  constexpr int kNumRows = 1000;

  ASSERT_OK(conn_->Execute("CREATE EXTENSION IF NOT EXISTS vector"));
  ASSERT_OK(conn_->Execute("CREATE TABLE vectors (id int PRIMARY KEY, embedding vector(3))"));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO vectors SELECT i, format('[%s,%s,%s]', i, i + 1, i + 2)::vector "
      "FROM generate_series(1, $0) i", kNumRows));
  ASSERT_OK(conn_->Execute(
      "CREATE INDEX ON vectors USING ybhnsw (embedding vector_l2_ops)"));

  const std::string search_query =
      "SELECT id FROM vectors ORDER BY embedding <-> '[1, 2, 3]' LIMIT 5";

  // Drive searches continuously so the sampler observes the (deliberately slowed) search.
  thread_holder_.AddThreadFunctor(
      [this, &stop = thread_holder_.stop_flag(), search_query] {
    auto conn = ASSERT_RESULT(Connect());
    while (!stop) {
      ASSERT_RESULT(conn.FetchRows<int32_t>(search_query));
    }
  });

  // Let ASH take several samples.
  SleepFor(kSamplingIntervalMs * 40ms * kTimeMultiplier);
  thread_holder_.Stop();

  const auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(
      "SELECT queryid FROM pg_stat_statements "
      "WHERE query LIKE 'SELECT id FROM vectors ORDER BY%'"));

  const auto count = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM yb_active_session_history "
      "WHERE wait_event = 'VectorIndex_Search' AND query_id = $0", query_id)));
  ASSERT_GT(count, 0)
      << "ASH recorded no VectorIndex_Search samples carrying the search query_id; the wait "
      << "event was either not entered or not attributed to the originating query.";
}

// The wait event aux of a read is the OID of the relation which is read, and the aux of a flush
// of buffered writes is the OID of the relation they belong to when they all belong to one.
TEST_F_EX(PgAshTest, ReadsReportRelationOid, PgAshRelationOidTest) {
  static constexpr auto kCatalogRelName = "pg_statistic_ext_data";
  static constexpr auto kTableName = "ash_relation_oid_test";
  static constexpr auto kRowsPerInsert = 100;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (0, 0)", kTableName));

  // Read both relations continuously so the sampler observes the (deliberately slowed) reads.
  thread_holder_.AddThreadFunctor([this, &stop = thread_holder_.stop_flag()] {
    auto conn = ASSERT_RESULT(Connect());
    while (!stop) {
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT COUNT(*) FROM $0", kCatalogRelName)));
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT COUNT(*) FROM $0", kTableName)));
    }
  });

  // A multi row insert buffers its writes and flushes them in one request. The table has no
  // secondary index, so the flushed operations all belong to it and the flush reports its OID.
  thread_holder_.AddThreadFunctor([this, &stop = thread_holder_.stop_flag()] {
    auto conn = ASSERT_RESULT(Connect());
    for (int i = 0; !stop; ++i) {
      ASSERT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 SELECT i, i FROM generate_series($1, $2) i",
          kTableName, i * kRowsPerInsert + 1, (i + 1) * kRowsPerInsert));
    }
  });

  const auto ash_query = Format(
      "SELECT COUNT(*) FILTER (WHERE wait_event = 'CatalogRead' "
      "  AND wait_event_aux = '$0'::regclass::oid::text) > 0 "
      "AND COUNT(*) FILTER (WHERE wait_event = 'TableRead' "
      "  AND wait_event_aux = '$1'::regclass::oid::text) > 0 "
      "AND COUNT(*) FILTER (WHERE wait_event = 'StorageFlush' "
      "  AND wait_event_aux = '$1'::regclass::oid::text) > 0 "
      "FROM yb_active_session_history",
      kCatalogRelName, kTableName);
  const auto status = WaitFor([this, &ash_query]() -> Result<bool> {
    return conn_->FetchRow<bool>(ash_query);
  }, 60s * kTimeMultiplier,
     "wait for CatalogRead, TableRead and StorageFlush samples with their relation OID");
  thread_holder_.Stop();
  ASSERT_OK(status);
}

// With write pipelining the write is acked before Raft replication. Check that the tracking
// WaitForAsyncWrite RPC and the deferred commit both attribute their waits to the issuing
// statement instead of landing at query_id 0.
TEST_F_EX(PgAshTest, WritePipeliningWaitAttributedToStatement, PgAshWritePipeliningTest) {
  static constexpr auto kTableName = "pipelined_tbl";
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));

  thread_holder_.AddThreadFunctor([this, &stop = thread_holder_.stop_flag()] {
    auto conn = ASSERT_RESULT(Connect());
    for (int i = 0; !stop; i += 2) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
      ASSERT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 VALUES ($1, 0), ($2, 0)", kTableName, i, i + 1));
      ASSERT_OK(conn.CommitTransaction());
    }
  });

  // Let ASH take several samples.
  SleepFor(kSamplingIntervalMs * 40ms * kTimeMultiplier);
  thread_holder_.Stop();

  const auto query_id = ASSERT_RESULT(conn_->FetchRow<int64_t>(Format(
      "SELECT queryid FROM pg_stat_statements WHERE query LIKE 'INSERT INTO $0%'", kTableName)));

  // yb_active_session_history is node-local, so aggregate across all tservers.
  int64_t attributed = 0;
  int64_t drained = 0;
  for (auto* ts : cluster_->tserver_daemons()) {
    auto conn = ASSERT_RESULT(ConnectToTs(*ts));
    attributed += ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history "
        "WHERE wait_event = 'Raft_WaitingForPipelinedReplication' AND query_id = $0", query_id)));
    // Also make sure we aren't seeing any unattributed Raft_WaitingForReplication events.
    const auto unattributed = ASSERT_RESULT((conn.FetchRows<std::string, int64_t>(
        "SELECT wait_event, COUNT(*) FROM yb_active_session_history "
        "WHERE query_id = 0 AND wait_event IN "
        "('Raft_WaitingForPipelinedReplication', 'YBClient_WaitingForPipelinedWrites', "
        "'Raft_WaitingForReplication') "
        "GROUP BY 1 ORDER BY 2 DESC")));
    for (const auto& [event, count] : unattributed) {
      ADD_FAILURE() << count << " " << event << " samples with query_id=0 on tserver "
                    << ts->uuid() << "; pipelining is dropping ASH metadata.";
    }
    drained += ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM yb_active_session_history "
        "WHERE wait_event = 'YBClient_WaitingForPipelinedWrites' AND query_id != 0"));
  }
  ASSERT_GT(attributed, 0) << "No Raft_WaitingForPipelinedReplication samples carrying the "
                           << "INSERT's query_id; not entered, or not attributed.";
  ASSERT_GT(drained, 0) << "No attributed YBClient_WaitingForPipelinedWrites samples; the commit "
                        << "was not deferred behind the async writes, or the drain is not "
                        << "instrumented.";
}

YB_STRONGLY_TYPED_BOOL(InTxnBlock);

class PgAshObjectLockTest : public PgAshSingleNode {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgAshSingleNode::UpdateMiniClusterOptions(options);
    // Object locking is on by default only in release builds.
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->insert(flags->end(), {
          "--enable_object_locking_for_table_locks=true",
          "--ysql_yb_ddl_transaction_block_enabled=true",
          "--ysql_enable_concurrent_ddl=true",
          "--ysql_yb_enable_invalidation_messages=true",
          // Refresh lock waiters several times during the test. A refresh re-runs the local lock
          // acquire on a different thread, and re-sends the global lock request to the master.
          Format("--refresh_waiter_timeout_ms=$0", ToMilliseconds(kRefreshWaiterTimeout)),
      });
    }
  }

 protected:
  static constexpr auto kRefreshWaiterTimeout = 500ms;

  // Runs blocked_stmt on a new connection while a transaction that ran blocker_stmt holds a
  // conflicting object lock, and returns the query id of blocked_stmt.
  // Holds the lock until ASH has sampled the YSQL wait on AcquireObjectLock, and each of the
  // TServer wait_events after the waiter was refreshed. A refresh resumes the local waiter on
  // another thread, and makes the tserver re-send a global lock request to the master. Verifies
  // that the samples taken after the refresh still carry blocked_stmt's query id (#33303).
  Result<int64_t> RunBlockedStatement(
      const std::string& blocker_stmt, const std::string& blocked_stmt,
      const std::vector<std::string>& wait_events) {
    RETURN_NOT_OK(conn_->Execute("CREATE TABLE t (k INT)"));
    const auto start_time = VERIFY_RESULT(conn_->FetchRow<std::string>("SELECT now()::text"));
    // Declared before blocker: on an early return, blocker's connection closes, releasing its lock,
    // before the thread holder joins the blocked thread.
    TestThreadHolder thread_holder;
    auto blocker = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(blocker.Execute("BEGIN"));
    RETURN_NOT_OK(RunStatement(blocker, blocker_stmt, InTxnBlock::kTrue));

    thread_holder.AddThreadFunctor([this, &blocked_stmt] {
      auto conn = ASSERT_RESULT(Connect());
      ASSERT_OK(RunStatement(conn, blocked_stmt, InTxnBlock::kFalse));
    });
    RETURN_NOT_OK(WaitFor([this, &wait_events, &start_time]() -> Result<bool> {
      for (const auto& wait_event : wait_events) {
        if (VERIFY_RESULT(CountSamplesAfterRefresh(start_time, wait_event, "query_id != 0")) == 0) {
          return false;
        }
      }
      return VERIFY_RESULT(conn_->FetchRow<int64_t>(
          "SELECT COUNT(*) FROM yb_active_session_history WHERE wait_event_component = 'YSQL' "
          "AND wait_event = 'WaitingOnTServer' AND wait_event_aux = 'AcquireObjectLock'")) > 0;
    }, 30s * kTimeMultiplier, "Wait for ASH to sample the object lock wait after a refresh"));
    RETURN_NOT_OK(blocker.CommitTransaction());
    thread_holder.JoinAll();

    const auto query_id = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT queryid FROM pg_stat_statements WHERE query = '$0'", blocked_stmt)));
    LOG(INFO) << "Query id of '" << blocked_stmt << "': " << query_id << ", ASH samples:\n"
              << VERIFY_RESULT(conn_->FetchAllAsString(
                     "SELECT wait_event_component, wait_event, wait_event_aux, query_id, "
                     "COUNT(*) FROM yb_active_session_history GROUP BY 1, 2, 3, 4 ORDER BY 1, 2",
                     ", ", "\n"));
    for (const auto& wait_event : wait_events) {
      SCHECK_GT(
          VERIFY_RESULT(CountSamplesAfterRefresh(
              start_time, wait_event, Format("query_id = $0", query_id))), 0,
          IllegalState, Format("No $0 samples with the query id after a refresh", wait_event));
    }
    return query_id;
  }

  // Counts the TServer samples of wait_event that match query_id_filter, and were taken at least
  // two waiter refreshes after the first sample of wait_event since start_time.
  Result<int64_t> CountSamplesAfterRefresh(
      const std::string& start_time, const std::string& wait_event,
      const std::string& query_id_filter) {
    return conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history "
        "WHERE wait_event_component = 'TServer' AND wait_event = '$0' AND $1 AND sample_time >= ("
        "  SELECT MIN(sample_time) FROM yb_active_session_history "
        "  WHERE wait_event_component = 'TServer' AND wait_event = '$0' "
        "  AND sample_time >= '$2'::timestamptz) + interval '$3 milliseconds'",
        wait_event, query_id_filter, start_time, ToMilliseconds(2 * kRefreshWaiterTimeout)));
  }

  static Status RunStatement(PGConn& conn, const std::string& stmt, InTxnBlock in_txn_block) {
    if (stmt.starts_with("SELECT")) {
      return ResultToStatus(conn.Fetch(stmt));
    }
    if (!in_txn_block && stmt.starts_with("LOCK")) {
      // LOCK TABLE is only allowed in a transaction block.
      RETURN_NOT_OK(conn.Execute("BEGIN"));
      RETURN_NOT_OK(conn.Execute(stmt));
      return conn.CommitTransaction();
    }
    return conn.Execute(stmt);
  }

  Result<int64_t> CountSamples(const std::string& wait_event, int64_t query_id) {
    return conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history "
        "WHERE wait_event = '$0' AND query_id = $1", wait_event, query_id));
  }

  // The backend blocked on the lock should report waiting on the AcquireObjectLock RPC.
  Status VerifyYsqlWaitingOnTServer(int64_t query_id) {
    const auto count = VERIFY_RESULT(conn_->FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM yb_active_session_history WHERE wait_event_component = 'YSQL' "
        "AND wait_event = 'WaitingOnTServer' AND wait_event_aux = 'AcquireObjectLock' "
        "AND query_id = $0", query_id)));
    SCHECK_GT(count, 0, IllegalState, "No YSQL WaitingOnTServer samples for AcquireObjectLock");
    return Status::OK();
  }

  // Object lock waits must always be attributed to the query that waits.
  Status VerifyNoUnattributedObjectLockSamples() {
    const auto count = VERIFY_RESULT(conn_->FetchRow<int64_t>(
        "SELECT COUNT(*) FROM yb_active_session_history "
        "WHERE wait_event LIKE 'ObjectLock_%' AND query_id = 0"));
    SCHECK_EQ(count, 0, IllegalState, "Found object lock wait samples with query_id 0");
    return Status::OK();
  }
};

// A local (ACCESS SHARE) lock waits in the tserver's object lock wait queue behind a granted
// ACCESS EXCLUSIVE lock. Before #36622, this showed up only as OnCpu_Active in YSQL, with no
// sample of the wait in the tserver.
// Uses LOCK TABLE rather than a DML: a DML takes its relation locks during parse analysis, before
// YSQL computes the query id, so its lock wait is attributed to kQueryIdForUncomputedQueryId.
TEST_F(PgAshObjectLockTest, LocalLockWait) {
  const auto query_id = ASSERT_RESULT(RunBlockedStatement(
      "LOCK TABLE t IN ACCESS EXCLUSIVE MODE", "LOCK TABLE t IN ACCESS SHARE MODE",
      {"ObjectLock_WaitInQueue"}));
  ASSERT_GT(ASSERT_RESULT(CountSamples("ObjectLock_WaitInQueue", query_id)), 0);
  ASSERT_OK(VerifyYsqlWaitingOnTServer(query_id));
  ASSERT_OK(VerifyNoUnattributedObjectLockSamples());
}

// A DDL's global (ACCESS EXCLUSIVE) lock is acquired via the master, which waits for it in the
// tserver's object lock wait queue behind a DML's ACCESS SHARE lock. The requesting tserver shows
// ObjectLock_WaitOnMaster, and the tserver holding the conflicting lock shows
// ObjectLock_WaitInQueue for the master's request. Both must carry the DDL's query id across the
// waiter refreshes, which re-send the request to the master (#33303).
TEST_F(PgAshObjectLockTest, GlobalLockWait) {
  const auto query_id = ASSERT_RESULT(RunBlockedStatement(
      "SELECT * FROM t", "ALTER TABLE t ADD COLUMN v INT",
      {"ObjectLock_WaitOnMaster", "ObjectLock_WaitInQueue"}));
  ASSERT_GT(ASSERT_RESULT(CountSamples("ObjectLock_WaitOnMaster", query_id)), 0);
  ASSERT_GT(ASSERT_RESULT(CountSamples("ObjectLock_WaitInQueue", query_id)), 0);
  ASSERT_OK(VerifyYsqlWaitingOnTServer(query_id));
  ASSERT_OK(VerifyNoUnattributedObjectLockSamples());
}

} // namespace yb::pgwrapper
