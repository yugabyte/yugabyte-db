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

#include <atomic>
#include <cmath>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <semaphore>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "yb/client/client-test-util.h"
#include "yb/client/table_info.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/opid.h"
#include "yb/common/opid.pb.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.proxy.h"

#include "yb/gutil/casts.h"

#include "yb/integration-tests/backfill-test-util.h"
#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/external_mini_cluster_validator.h"

#include "yb/master/master.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_admin.pb.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_error.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/messenger.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/physical_time.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/string_util.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/thread_pool.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_bool(TEST_block_do_backfill);
DECLARE_bool(ysql_disable_index_backfill);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_yb_disable_wait_for_backends_catalog_version);
DECLARE_int32(rpc_workers_limit);
DECLARE_string(ysql_yb_test_block_index_phase);

METRIC_DECLARE_entity(cluster);
METRIC_DECLARE_counter(backfill_aborted);
METRIC_DECLARE_counter(unique_index_verification_outcome_clean);
METRIC_DECLARE_counter(unique_index_verification_versions_scanned);
METRIC_DECLARE_histogram(handler_latency_yb_master_MasterDdl_BackfillIndex);

using namespace std::literals;

namespace yb::pgwrapper {

namespace {

constexpr auto kColoDbName = "colodb";
const auto kDatabaseName = "yugabyte"s;
constexpr auto kIndexName = "iii";
constexpr auto kTableName = "ttt";
const auto kCommandConcurrently = "CREATE INDEX CONCURRENTLY"s;
const auto kCommandNonconcurrently = "CREATE INDEX NONCONCURRENTLY"s;
const auto kPhase = "phase"s;
const auto kPhaseBackfilling = "backfilling"s;
const auto kPhaseInitializing = "initializing"s;
const client::YBTableName kYBTableName(YQLDatabase::YQL_DATABASE_PGSQL, kDatabaseName, kTableName);

bool HasObjectNotFound(const Status& status) {
  return !status.ok() &&
          status.ToString().contains(
              master::MasterErrorPB::Code_Name(master::MasterErrorPB::OBJECT_NOT_FOUND));
}

bool HasIndexNotFound(const Status& status) {
  static const std::regex kRegex{R"(Index.*not found)"};
  return !status.ok() && std::regex_search(status.ToString(), kRegex);
}

}  // namespace

YB_DEFINE_ENUM(IndexStateFlag, (kIndIsLive)(kIndIsReady)(kIndIsValid));
typedef EnumBitSet<IndexStateFlag> IndexStateFlags;

class PgIndexBackfillTest : public LibPqTestBase, public ::testing::WithParamInterface<bool> {
 public:
  void SetUp() override {
    LibPqTestBase::SetUp();
    // pg_stat_progress_create_index is node-wide and the tests expect exactly their own rows.
    ASSERT_OK(WaitForListenNotifyBootstrap());
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kDatabaseName)));
  }

  bool EnableTableLocks() const { return GetParam(); }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.push_back("--ysql_disable_index_backfill=false");
    options->extra_master_flags.push_back(
        Format("--ysql_num_shards_per_tserver=$0", kTabletsPerServer));
    options->extra_master_flags.push_back("--master_ysql_operation_lease_ttl_ms=10000");
    options->extra_tserver_flags.push_back("--ysql_disable_index_backfill=false");
    options->extra_tserver_flags.push_back(
        Format("--ysql_num_shards_per_tserver=$0", kTabletsPerServer));

    const bool enable_table_locks = EnableTableLocks();
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ !enable_table_locks);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ !enable_table_locks);
    if (enable_table_locks) {
      options->extra_master_flags.push_back("--enable_ysql_operation_lease=true");

      options->extra_tserver_flags.push_back("--enable_ysql_operation_lease=true");
      options->extra_tserver_flags.push_back("--TEST_tserver_enable_ysql_lease_refresh=true");
    }
    // Disable auto analyze in this test suite because it introduces flakiness of metrics.
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
  }

  Status CheckIndexConsistency(const std::string& index_name) {
    LOG(INFO) << "Running index consistency checker for index: " << index_name;
    RETURN_NOT_OK(conn_->Fetch(Format("SELECT yb_index_check('$0'::regclass)", index_name)));
    LOG(INFO) << "Index consistency check successfully completed for index: " << index_name;
    return Status::OK();
  }

 protected:
  // Arbitrary time in the past (2023-11-14) to pin CREATE INDEX's origination time to.
  static constexpr MicrosTime kPinnedOriginationTime = 1'700'000'000'000'000;
  static constexpr MicrosTime kSecondPinnedOriginationTime = kPinnedOriginationTime + 1'000'000;

  static Status PinOriginationTime(PGConn& conn, MicrosTime time) {
    return conn.ExecuteFormat("SET yb_origination_time_override = $0", time);
  }

  using IndexOriginations = std::set<std::pair<TableId, MicrosTime>>;

  // Collects the (index, origination time) pairs that daemons log as they run backfill chunks.
  // Needs vmodule tablet=1 on those daemons.  Each daemon has at most one log listener, so this
  // replaces any LogWaiter on them.
  class BackfillOriginationCollector : public ExternalDaemon::StringListener {
   public:
    explicit BackfillOriginationCollector(std::vector<ExternalTabletServer*> daemons)
        : daemons_(std::move(daemons)) {
      for (auto* daemon : daemons_) {
        daemon->SetLogListener(this);
      }
    }

    ~BackfillOriginationCollector() {
      for (auto* daemon : daemons_) {
        daemon->RemoveLogListener(this);
      }
    }

    IndexOriginations originations() const {
      std::lock_guard lock(mutex_);
      return originations_;
    }

   private:
    void Handle(const GStringPiece& s) override {
      static const std::regex kPattern(R"(Backfilling index (\S+) with origination time (\d+))");
      std::cmatch match;
      if (!std::regex_search(s.data(), s.data() + s.size(), match, kPattern)) {
        return;
      }
      std::lock_guard lock(mutex_);
      originations_.emplace(match[1].str(), std::stoull(match[2].str()));
    }

    const std::vector<ExternalTabletServer*> daemons_;
    mutable std::mutex mutex_;
    IndexOriginations originations_ GUARDED_BY(mutex_);
  };

  // Waits until every index in expected has been backfilled, then checks that the backfills
  // carried exactly these (index name, origination time) pairs.
  Status CheckBackfillOriginations(
      const BackfillOriginationCollector& collector,
      const std::map<std::string, MicrosTime>& expected) {
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    std::map<TableId, std::string> name_by_id;
    for (const auto& [name, _] : expected) {
      name_by_id[VERIFY_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, name))] = name;
    }
    const auto get_originations_by_name = [&] {
      std::set<std::pair<std::string, MicrosTime>> result;
      for (const auto& [index_id, time] : collector.originations()) {
        const auto it = name_by_id.find(index_id);
        result.emplace(it == name_by_id.end() ? index_id : it->second, time);
      }
      return result;
    };

    // Master may backfill the indexes one at a time, so some may not have started yet.
    RETURN_NOT_OK(WaitFor(
        [&] {
          std::set<std::string> backfilled;
          for (const auto& [name, _] : get_originations_by_name()) {
            backfilled.insert(name);
          }
          for (const auto& [name, _] : expected) {
            if (!backfilled.contains(name)) {
              return false;
            }
          }
          return true;
        },
        MonoDelta::FromSeconds(kTimeMultiplier * 60), "every index backfilled"));

    const auto actual = get_originations_by_name();
    const std::set<std::pair<std::string, MicrosTime>> expected_set(
        expected.begin(), expected.end());
    SCHECK(
        actual == expected_set, IllegalState,
        Format("Backfill origination times: got $0, expected $1", actual, expected_set));
    return Status::OK();
  }

  Result<bool> IsAtTargetIndexStateFlags(
      const std::string& index_name,
      const IndexStateFlags& target_index_state_flags) {
    Result<IndexStateFlags> res = GetIndexStateFlags(index_name);
    IndexStateFlags actual_index_state_flags;
    if (res.ok()) {
      actual_index_state_flags = res.get();
    } else if (res.status().IsNotFound()) {
      LOG(WARNING) << res.status();
      return false;
    } else {
      return res.status();
    }

    if (actual_index_state_flags < target_index_state_flags) {
      LOG(INFO) << index_name
                << " not yet at target index state flags "
                << ToString(target_index_state_flags);
      return false;
    } else if (actual_index_state_flags > target_index_state_flags) {
      return STATUS(RuntimeError,
                    Format("$0 exceeded target index state flags $1",
                           index_name,
                           target_index_state_flags));
    }
    return true;
  }

  Status WaitForIndexStateFlags(const IndexStateFlags& index_state_flags,
                                const std::string& index_name = kIndexName) {
    RETURN_NOT_OK(WaitFor(
        [this, &index_name, &index_state_flags] {
          return IsAtTargetIndexStateFlags(index_name, index_state_flags);
        },
        30s,
        Format("get index state flags: $0", index_state_flags)));
    return Status::OK();
  }

  template <class... Args>
  Status WaitForIndexProgressOutput(
      const std::string& columns, const std::tuple<Args...>& expected) {
    return WaitForIndexProgressOutputImpl<decltype(expected), Args...>(columns, expected);
  }

  template <class T>
  Status WaitForIndexProgressOutput(const std::string& columns, const T& expected) {
    return WaitForIndexProgressOutputImpl<T, T>(columns, expected);
  }

  Status WaitForIndexScan(const std::string& query) {
    return WaitFor(
        [this, &query] {
          return conn_->HasIndexScan(query);
        },
        30s,
        "Wait for IndexScan");
  }

  bool HasClientTimedOut(const Status& s);
  void TestSimpleBackfill(const std::string& table_create_suffix = "");
  void TestLargeBackfill(const int num_rows);
  void TestRetainDeleteMarkers(const std::string& db_name);
  void TestRetainDeleteMarkersRecovery(const std::string& db_name, bool use_multiple_requests);
  Status TestInsertsWhileCreatingIndex(bool expect_missing_row, bool txn_blocks);

  // Starts writers on thread_holder that insert into kTableName until the holder stops them, and
  // returns once every writer is connected.  Each iteration is one autocommit INSERT, or with
  // txn_blocks, a transaction block of one INSERT ... RETURNING over the extended query protocol.
  // Writer t's n-th commit inserts n * counts.size() + t, retried with the same value after a
  // failure, so counts enumerates the committed values exactly.  The writers update counts until
  // the holder joins them.  A failure must carry a message from allowed_msgs.
  void StartConcurrentWriters(
      TestThreadHolder* thread_holder, std::span<int> counts,
      const std::vector<std::string>& allowed_msgs, bool txn_blocks);

  const int kTabletsPerServer = RegularBuildVsSanitizers(8, 2);

  std::unique_ptr<PGConn> conn_;
  TestThreadHolder thread_holder_;

  std::string GenerateSplitClause(int num_rows, int num_tablets) {
    std::string split_clause = "SPLIT AT VALUES (";
    for (int i = 1; i < num_tablets; ++i) {
      if (i > 1) {
        split_clause += ", ";
      }
      split_clause += Format("($0)", i * num_rows / num_tablets + 1);
    }
    split_clause += ")";
    return split_clause;
  }

  Result<IndexStateFlags> GetIndexStateFlags(const std::string& index_name) {
    const std::string quoted_index_name = PqEscapeLiteral(index_name);

    PGResultPtr res = VERIFY_RESULT(conn_->FetchFormat(
        "SELECT indislive, indisready, indisvalid"
        " FROM pg_class INNER JOIN pg_index ON pg_class.oid = pg_index.indexrelid"
        " WHERE pg_class.relname = $0",
        quoted_index_name));
    if (PQntuples(res.get()) == 0) {
      return STATUS_FORMAT(NotFound, "$0 not found in pg_class and/or pg_index", quoted_index_name);
    }
    if (int num_cols = PQnfields(res.get()) != 3) {
      return STATUS_FORMAT(Corruption, "got unexpected number of columns: $0", num_cols);
    }

    IndexStateFlags index_state_flags;
    if (VERIFY_RESULT(GetValue<bool>(res.get(), 0, 0))) {
      index_state_flags.Set(IndexStateFlag::kIndIsLive);
    }
    if (VERIFY_RESULT(GetValue<bool>(res.get(), 0, 1))) {
      index_state_flags.Set(IndexStateFlag::kIndIsReady);
    }
    if (VERIFY_RESULT(GetValue<bool>(res.get(), 0, 2))) {
      index_state_flags.Set(IndexStateFlag::kIndIsValid);
    }

    return index_state_flags;
  }

 private:
  template <class T, class... Args>
  Status WaitForIndexProgressOutputImpl(const std::string& columns, const T& expected) {
    const auto query = Format("SELECT $0 FROM pg_stat_progress_create_index", columns);
    return WaitFor(
        [this, &query, &expected]() -> Result<bool> {
          auto values = VERIFY_RESULT(conn_->FetchRows<Args...>(query));
          if (values.size() == 0) {
            // Likely the index doesn't exist yet.
            return false;
          }
          SCHECK_EQ(values.size(), 1, IllegalState, "unexpected number of rows");
          return values[0] == expected;
        },
        30s * kTimeMultiplier,
        Format("Wait on index progress columns $0", columns));
  }

  class PgRetainDeleteMarkersValidator final : public itest::RetainDeleteMarkersValidator {
    using Base = itest::RetainDeleteMarkersValidator;

   public:
    PgRetainDeleteMarkersValidator(
        ExternalMiniCluster* cluster, client::YBClient* client,
        PGConn* conn, const std::string& db_name)
        : Base(cluster, client, db_name), conn_(*CHECK_NOTNULL(conn)) {
    }

   private:
    Status RestartCluster() override {
      RETURN_NOT_OK(Base::RestartCluster());
      conn_.Reset(); // Should be enough to restore connection after the cluster restart.
      return Status::OK();
    }

    Status CreateIndex(const std::string &index_name, const std::string &table_name) override {
      return conn_.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", index_name, table_name);
    }

    Status CreateTable(const std::string &table_name) override {
      return conn_.ExecuteFormat("CREATE TABLE $0 (i int)", table_name);
    }

    PGConn& conn_;
  };
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTest, ::testing::Bool());

namespace {

Result<int> TotalBackfillRpcMetric(ExternalMiniCluster* cluster, const char* type) {
  int total_rpc_calls = 0;
  constexpr auto metric_name = "handler_latency_yb_tserver_TabletServerAdminService_BackfillIndex";
  for (auto ts : cluster->tserver_daemons()) {
    auto val = VERIFY_RESULT(ts->GetMetric<int64>("server", "yb.tabletserver", metric_name, type));
    total_rpc_calls += val;
    VLOG(1) << ts->bind_host() << " for " << type << " returned " << val;
  }
  return total_rpc_calls;
}

Result<int> TotalBackfillRpcCalls(ExternalMiniCluster* cluster) {
  return TotalBackfillRpcMetric(cluster, "total_count");
}

Result<int64_t> BackfillAbortedCount(ExternalMiniCluster* cluster) {
  auto* master = cluster->GetLeaderMaster();
  return master->GetMetric<int64>(
      &METRIC_ENTITY_cluster, nullptr, &METRIC_backfill_aborted, "value");
}

Result<double> AvgBackfillRpcLatencyInMicros(ExternalMiniCluster* cluster) {
  auto num_calls = VERIFY_RESULT(TotalBackfillRpcMetric(cluster, "total_count"));
  double total_latency = VERIFY_RESULT(TotalBackfillRpcMetric(cluster, "total_sum"));
  return total_latency / num_calls;
}

} // namespace

bool PgIndexBackfillTest::HasClientTimedOut(const Status& s) {
  if (!s.IsNetworkError()) {
    return false;
  }

  // The client timeout is set using the same backfill_index_client_rpc_timeout_ms for
  // postgres-tserver RPC and tserver-master RPC.  Since they are the same value, it _may_ be
  // possible for either timeout message to show up, so accept either, even though the
  // postgres-tserver timeout is far more likely to show up.
  //
  // The first is postgres-tserver; the second is tserver-master.
  const std::string msg = s.message().ToBuffer();
  return msg.find("timed out after") != std::string::npos ||
         msg.find("Timed out waiting for Backfill Index") != std::string::npos;
}

void PgIndexBackfillTest::TestSimpleBackfill(const std::string& table_create_suffix) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (c CHAR, i INT, p POINT) $1", kTableName, table_create_suffix));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES ('a', 0, '(1, 2)'), ('y', -5, '(0, -2)'), ('b', 100, '(868, 9843)')",
      kTableName));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (c ASC)", kTableName));

  // Index scan to verify contents of index table.
  const auto query = Format("SELECT c, i FROM $0 ORDER BY c", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));

  const auto rows = ASSERT_RESULT((conn_->FetchRows<char, int32_t>(query)));
  ASSERT_EQ(rows, (decltype(rows){{'a', 0}, {'b', 100}, {'y', -5}}));
}


// Checks that retain_delete_markers is false after index creation.
void PgIndexBackfillTest::TestRetainDeleteMarkers(const std::string& db_name) {
  ASSERT_OK(EnsureClientCreated());
  PgRetainDeleteMarkersValidator{ cluster_.get(), client_.get(), conn_.get(), db_name }.Test();
}

// Test that retain_delete_markers is recovered after not being properly set after index backfill.
void PgIndexBackfillTest::TestRetainDeleteMarkersRecovery(
    const std::string& db_name, bool use_multiple_requests) {
  ASSERT_OK(EnsureClientCreated());
  auto validator =
      PgRetainDeleteMarkersValidator{ cluster_.get(), client_.get(), conn_.get(), db_name };
  validator.TestRecovery(use_multiple_requests);
}

void PgIndexBackfillTest::TestLargeBackfill(const int num_rows) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));

  // Insert bunch of rows.
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))",
      kTableName,
      num_rows));

  // Create index.
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i ASC)", kTableName));

  // All rows should be in the index.
  const std::string query = Format(
      "SELECT COUNT(*) FROM $0 WHERE i > 0",
      kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  auto actual_num_rows = ASSERT_RESULT(conn_->FetchRow<PGUint64>(query));
  ASSERT_EQ(actual_num_rows, num_rows);
}

// Make sure that backfill works.
TEST_P(PgIndexBackfillTest, Simple) {
  TestSimpleBackfill();
}

TEST_P(PgIndexBackfillTest, WaitForSplitsToComplete) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  // TODO(#32565): remove this override once backfill pins history at its read time.  The pgwrapper
  // harness (PgWrapperTestBase) runs tservers with timestamp_history_retention_interval_sec=0.
  // Under that default, the post-split compaction of the child tablets would commit a history
  // cutoff at its own start time, past the backfill safe time picked moments earlier by the CREATE
  // INDEX below, and the backfill read would then be rejected as SnapshotTooOld, failing the
  // backfill terminally.  Restore the production retention interval so the backfill read time
  // survives the compaction.
  ASSERT_OK(cluster_->SetFlagOnTServers("timestamp_history_retention_interval_sec", "900"));
  constexpr int kNumRows = 1000;
  // Use 1 tablet so we guarantee we have a middle key to split by.
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  const TabletId tablet_to_split = ASSERT_RESULT(GetSingleTabletId(kTableName));
  // Flush the data to generate SST files that can be split.
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kDatabaseName, kTableName));
  // A replica whose apply lands in the regular DB after the admin flush switched its memtable
  // defers the intents flush by intents_flush_max_delay_ms (2s), then forces a regular DB flush.
  // The rest is headroom for that flush, which has stalled for an unexplained ~3s on that replica.
  ASSERT_OK(client->FlushTables({table_id}, 10s * kTimeMultiplier));

  // Create a split that will not complete until we set the test flag to true.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_tserver_get_split_key", "true"));
  auto proxy = cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>();
  master::SplitTabletRequestPB req;
  req.set_tablet_id(tablet_to_split);
  req.set_split_factor(cluster_->GetSplitFactor());
  master::SplitTabletResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(30s * kTimeMultiplier);
  rpc::RpcController controller;
  ASSERT_OK(proxy.SplitTablet(req, &resp, &controller));

  // The create index should fail while there is an ongoing split.
  auto status = conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName);
  ASSERT_TRUE(status.message().ToBuffer().find("failed") != std::string::npos);

  // Drop the index since we don't automatically clean it up.
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
  // Allow the split to complete. We intentionally do not wait for the split to complete before
  // trying to create the index again, to validate that in a normal case (in which we don't have
  // a split that is stuck), the timeout on FLAGS_index_backfill_tablet_split_completion_timeout_sec
  // is large enough to allow for splits to complete.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_tserver_get_split_key", "false"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
}

// Make sure that partial indexes work for index backfill.
TEST_P(PgIndexBackfillTest, Partial) {
  constexpr int kNumRows = 7;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(-1, -$1, -1))",
      kTableName,
      kNumRows));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i ASC) WHERE j > -5", kTableName));

  // Index scan to verify contents of index table.
  {
    const auto query = Format("SELECT j FROM $0 WHERE j > -3 ORDER BY i", kTableName);
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    const auto values = ASSERT_RESULT(conn_->FetchRows<int32_t>(query));
    ASSERT_EQ(values, (decltype(values){-1, -2}));
  }
  {
    const auto query = Format(
        "SELECT i FROM $0 WHERE j > -5 ORDER BY i DESC LIMIT 2",
        kTableName);
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    const auto values = ASSERT_RESULT(conn_->FetchRows<int32_t>(query));
    ASSERT_EQ(values, (decltype(values){4, 3}));
  }
}

// Make sure that expression indexes work for index backfill.
TEST_P(PgIndexBackfillTest, Expression) {
  constexpr int kNumRows = 9;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(11, 10 + $1))",
      kTableName,
      kNumRows));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 ((j % i))", kTableName));

  // Index scan to verify contents of index table.
  const std::string query = Format(
      "SELECT j, i, j % i as mod FROM $0 WHERE j % i = 2 ORDER BY i",
      kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  const auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, int32_t, int32_t>(query)));
  ASSERT_EQ(rows, (decltype(rows){{14, 4, 2}, {18, 8, 2}}));
}

// Make sure that unique indexes work when index backfill is enabled.
TEST_P(PgIndexBackfillTest, Unique) {
  constexpr int kNumRows = 3;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(11, 10 + $1))",
      kTableName,
      kNumRows));
  // Add row that would make j not unique.
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (99, 11)",
      kTableName,
      kNumRows));

  // Create unique index without failure.
  ASSERT_OK(conn_->ExecuteFormat("CREATE UNIQUE INDEX ON $0 (i ASC)", kTableName));
  // Index scan to verify contents of index table.
  const auto query = Format("SELECT * FROM $0 ORDER BY i", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  ASSERT_OK(conn_->FetchMatrix(query, 4, 2));

  // Create unique index with failure.
  auto status = conn_->ExecuteFormat("CREATE UNIQUE INDEX ON $0 (j ASC)", kTableName);
  ASSERT_NOK(status);
  const auto msg = status.message().ToBuffer();
  ASSERT_TRUE(msg.find("duplicate key value violates unique constraint") != std::string::npos)
      << status;
  ASSERT_EQ(PgsqlError::ValueFromStatus(status), YBPgErrorCode::YB_PG_UNIQUE_VIOLATION) << status;
}

// Make sure that indexes created in postgres nested DDL work and skip backfill (optimization).
TEST_P(PgIndexBackfillTest, NestedDdl) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  constexpr int kNumRows = 3;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int, UNIQUE (j))", kTableName));

  // Make sure that the index create was not multi-stage.
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kDatabaseName, kTableName));
  std::shared_ptr<client::YBTableInfo> table_info = std::make_shared<client::YBTableInfo>();
  Synchronizer sync;
  ASSERT_OK(client->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
  ASSERT_OK(sync.Wait());
  ASSERT_EQ(table_info->schema.version(), 1);

  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(11, 10 + $1))",
      kTableName,
      kNumRows));

  // Add row that violates unique constraint on j.
  Status status = conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (99, 11)",
      kTableName,
      kNumRows);
  ASSERT_NOK(status);
  const std::string msg = status.message().ToBuffer();
  ASSERT_TRUE(msg.find("duplicate key value") != std::string::npos) << status;
}

// Make sure that drop index works when index backfill is enabled (skips online schema migration for
// now)
TEST_P(PgIndexBackfillTest, Drop) {
  constexpr int kNumRows = 5;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(11, 10 + $1))",
      kTableName,
      kNumRows));

  // Create index.
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));

  // Drop index.
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

  // Ensure index is not used for scan.
  const std::string query = Format(
      "SELECT * FROM $0 ORDER BY i",
      kTableName);
  ASSERT_FALSE(ASSERT_RESULT(conn_->HasIndexScan(query)));
}

// Make sure deletes to nonexistent rows look like noops to clients.  This may seem too obvious to
// necessitate a test, but logic for backfill is special in that it wants nonexistent index deletes
// to be applied for the backfill process to use them.  This test guards against that logic being
// implemented incorrectly.
TEST_P(PgIndexBackfillTest, NonexistentDelete) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int PRIMARY KEY)", kTableName));

  // Delete to nonexistent row should return no rows.
  const auto values = ASSERT_RESULT(conn_->FetchRows<int32_t>(
      Format("DELETE FROM $0 WHERE i = 1 RETURNING i", kTableName)));
  ASSERT_TRUE(values.empty());
}

namespace {

// Transient errors that concurrent DMLs may hit during index DDL.  A caller that expects the DDL to
// bump the indexed table's schema version adds "schema version mismatch" itself.
const std::vector<std::string> kIndexDdlConcurrentDmlAllowedMsgs{
  "Errors occurred while reaching out to the tablet servers",
  "expired or aborted by a conflict",
  "Resource unavailable",
  "Transaction aborted",
  "Transaction was recently aborted",
};

bool MessageAllowed(const std::string& msg, const std::vector<std::string>& allowed_msgs) {
  return std::any_of(
      allowed_msgs.begin(), allowed_msgs.end(),
      [&msg](const std::string& allowed_msg) {
        return msg.find(allowed_msg) != std::string::npos;
      });
}

}  // namespace

// Characterize DMLs in explicit transaction blocks concurrent with DROP INDEX on the same table:
// the indexed table's schema version bump on index removal may abort them with "schema version
// mismatch".  In addition, a backend that has not yet seen the drop keeps maintaining the index and
// can hit the index table's tablets as they are deleted, because the schema version bump fence
// races with the deletion.  Every committed transaction must be fully reflected in the table.
TEST_P(PgIndexBackfillTest, ConcurrentTxnBlocksDuringDropIndex) {
  std::vector<std::string> allowed_msgs = kIndexDdlConcurrentDmlAllowedMsgs;
  allowed_msgs.emplace_back("schema version mismatch");
  // A backend that has not yet seen the drop keeps writing to the index table while its tablets are
  // deleted, and the lookup fails one of these two ways (#20942).
  allowed_msgs.emplace_back("Tablet deleted");
  allowed_msgs.emplace_back("OBJECT_NOT_FOUND");
  constexpr int kNumThreads = 3;
  constexpr int kInitialRows = 100;
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(-$1, -1))", kTableName, kInitialRows));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));

  std::array<int, kNumThreads> commit_counts;
  commit_counts.fill(0);
  // After commit_counts, so the holder's join runs before the array the writers update goes away.
  TestThreadHolder thread_holder;
  StartConcurrentWriters(&thread_holder, commit_counts, allowed_msgs, true /* txn_blocks */);
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
  thread_holder.Stop();

  uint64_t expected_rows = kInitialRows;
  for (const int count : commit_counts) {
    expected_rows += count;
  }
  ASSERT_EQ(
      ASSERT_RESULT(conn_->FetchRow<PGUint64>(Format("SELECT count(*) FROM $0", kTableName))),
      expected_rows);
  ASSERT_EQ(
      ASSERT_RESULT(conn_->FetchRow<PGUint64>(Format(
          "SELECT count(*) FROM pg_class WHERE relname = '$0'", kIndexName))),
      0);
}

// Make sure that index backfill on large tables backfills all data.
TEST_P(PgIndexBackfillTest, Large) {
  constexpr int kNumRows = 10000;
  TestLargeBackfill(kNumRows);
  auto expected_calls = cluster_->num_tablet_servers() * kTabletsPerServer;
  auto actual_calls = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  ASSERT_GE(actual_calls, expected_calls);
}

void PgIndexBackfillTest::StartConcurrentWriters(
    TestThreadHolder* thread_holder, std::span<int> counts,
    const std::vector<std::string>& allowed_msgs, bool txn_blocks) {
  const int num_threads = narrow_cast<int>(counts.size());
  // Shared with the writers: Wait can return on its lock-free path while the last CountDown still
  // holds the latch's mutex, so the latch must outlive that call.
  auto latch = std::make_shared<CountDownLatch>(num_threads);
  for (int thread_idx = 0; thread_idx < num_threads; ++thread_idx) {
    thread_holder->AddThreadFunctor([this, thread_idx, num_threads, counts, allowed_msgs,
                                     txn_blocks, latch, &stop = thread_holder->stop_flag()] {
      LOG(INFO) << "Begin writer thread " << thread_idx;
      auto conn = ASSERT_RESULT(Connect());
      latch->CountDown();
      while (!stop.load(std::memory_order_acquire)) {
        const int i = counts[thread_idx] * num_threads + thread_idx;
        Status s;
        if (txn_blocks) {
          s = conn.Execute("BEGIN");
          if (s.ok()) {
            s = ResultToStatus(conn.FetchRow<int32_t>(Format(
                "INSERT INTO $0 VALUES ($1) RETURNING i", kTableName, i)));
          }
          if (s.ok()) {
            s = conn.Execute("COMMIT");
          }
        } else {
          s = conn.ExecuteFormat("INSERT INTO $0 VALUES ($1)", kTableName, i);
        }
        if (s.ok()) {
          counts[thread_idx]++;
        } else {
          // Ignore transient errors that likely occur when changing index permissions.
          ASSERT_TRUE(s.IsNetworkError()) << s;
          const std::string msg = s.message().ToBuffer();
          ASSERT_TRUE(MessageAllowed(msg, allowed_msgs)) << s;
          LOG(INFO) << "transient error on i=" << i << ", msg: " << msg;
          if (txn_blocks) {
            ASSERT_OK(conn.RollbackTransaction());
          }
        }
      }
    });
  }
  latch->Wait();
}

// Cousin of TestIndexBackfill#insertsWhileCreatingIndex java test.  Writers insert while CREATE
// INDEX runs, autocommit or in transaction blocks.
Status PgIndexBackfillTest::TestInsertsWhileCreatingIndex(
    bool expect_missing_row, bool txn_blocks) {
  RETURN_NOT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));

  constexpr int kNumThreads = 4;
  std::array<int, kNumThreads> counts;
  counts.fill(0);
  std::vector<std::string> allowed_msgs = kIndexDdlConcurrentDmlAllowedMsgs;
  // TODO(#33037): drop this when CREATE INDEX stops bumping the indexed table's schema version.
  allowed_msgs.emplace_back("schema version mismatch");
  // After counts, so the holder's join runs before the array the writers update goes away.
  TestThreadHolder thread_holder;
  StartConcurrentWriters(&thread_holder, counts, allowed_msgs, txn_blocks);
  RETURN_NOT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i ASC)", kTableName));
  thread_holder.Stop();

  LOG(INFO) << "Check counts";
  const auto table_count = VERIFY_RESULT(conn_->FetchRow<PGUint64>(
      Format("SELECT count(*) FROM $0", kTableName)));
  const auto index_count = VERIFY_RESULT(conn_->FetchRow<PGUint64>(
      Format("WITH w AS (SELECT * FROM $0 ORDER BY i) SELECT count(*) FROM w", kTableName)));

  LOG(INFO) << "Table has " << table_count << " rows";
  LOG(INFO) << "Index has " << index_count << " rows";
  if (expect_missing_row) {
    SCHECK_NE(table_count, index_count, IllegalState, "row count should mismatch");
  } else {
    SCHECK_EQ(table_count, index_count, IllegalState, "row count should match");
  }

  LOG(INFO) << "Check individual elements";
  bool found_missing_row = false;
  for (int thread_idx = 0; thread_idx < kNumThreads; thread_idx++) {
    for (int n = 0; n < counts[thread_idx]; n++) {
      int i = n * kNumThreads + thread_idx;
      // Point index scan.
      auto values = VERIFY_RESULT(conn_->FetchRows<int32_t>(Format(
          "SELECT * FROM $0 WHERE i = $1", kTableName, i)));
      if (values.size() == 1) {
        SCHECK_EQ(values[0], i, IllegalState, "found corruption");
      } else {
        SCHECK_EQ(values.size(), 0, IllegalState, "unexpected number of rows");
        // Prefer LOG(ERROR) over ADD_FAILURE() since it fits in one line so is easier to read.
        LOG(ERROR) << "Index is missing element " << i;
        found_missing_row = true;
      }
    }
  }
  if (expect_missing_row && !found_missing_row) {
    return STATUS(IllegalState, "index should be missing a row");
  }
  return Status::OK();
}

class PgIndexBackfillTestEnableWait : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.insert(
        options->extra_tserver_flags.end(),
        {
          "--ysql_yb_disable_wait_for_backends_catalog_version=false",
          "--ysql_yb_index_state_flags_update_delay=0",
        });
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestEnableWait, ::testing::Bool());

TEST_P(PgIndexBackfillTestEnableWait, InsertsWhileCreatingIndexEnableWait) {
  ASSERT_OK(TestInsertsWhileCreatingIndex(false /* expect_missing_row */, false /* txn_blocks */));
}

// Every row a transaction block committed during CREATE INDEX is in the index.
TEST_P(PgIndexBackfillTest, TxnBlockInsertsWhileCreatingIndex) {
  ASSERT_OK(TestInsertsWhileCreatingIndex(false /* expect_missing_row */, true /* txn_blocks */));
}

class PgIndexBackfillTestDisableWait : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.insert(
        options->extra_tserver_flags.end(),
        {
          "--ysql_yb_disable_wait_for_backends_catalog_version=true",
          "--ysql_yb_index_state_flags_update_delay=0",
        });
  }
};

// TODO(bkolagani): Rework the tests for table-locks enabled case. GHI#26795
INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestDisableWait, ::testing::Values(false));

TEST_P(PgIndexBackfillTestDisableWait,
       YB_DISABLE_TEST_IN_TSAN(InsertsWhileCreatingIndexDisableWait)) {
  constexpr auto kNumTries = 5;

  for (int i = 0; i < kNumTries; ++i) {
    Status s = TestInsertsWhileCreatingIndex(true /* expect_missing_row */, false /* txn_blocks */);
    if (s.ok()) {
      return;
    }
    ASSERT_TRUE(s.IsIllegalState()) << s;
    ASSERT_STR_CONTAINS(s.message().ToBuffer(), "row count should mismatch");
    ASSERT_OK(conn_->ExecuteFormat("DROP TABLE $0", kTableName));
  }
  FAIL() << "Did not get row count mismatch in " << kNumTries << " tries";
}

class PgIndexBackfillTestChunking : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        Format("--TEST_backfill_paging_size=$0", kBatchSize));
    options->extra_tserver_flags.push_back(
        Format("--backfill_index_write_batch_size=$0", kBatchSize));
    options->extra_tserver_flags.push_back(
        Format("--ysql_prefetch_limit=$0", kPrefetchSize));
  }
  const int kBatchSize = 200;
  const int kPrefetchSize = 128;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestChunking, ::testing::Bool());

// Set batch size and prefetch limit such that:
// Each tablet requires multiple RPC calls from the master to complete backfill.
//     Also, set the ysql_prefetch_size small to ensure that each of these
//     `BACKFILL INDEX` calls will fetch data from the tserver at least 2 times.
// Fetch metrics to ensure that there have been > num_tablets rpc's.
TEST_P(
    PgIndexBackfillTestChunking, BackfillInChunks) {
  constexpr int kNumRows = 10000;
  TestLargeBackfill(kNumRows);

  const size_t effective_batch_size =
      static_cast<size_t>(kPrefetchSize * ceil(1.0 * kBatchSize / kPrefetchSize));
  const size_t min_expected_calls =
      static_cast<size_t>(ceil(1.0 * kNumRows / effective_batch_size));
  auto actual_calls = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  LOG(INFO) << "Had " << actual_calls << " backfill rpc calls. "
            << "Expected at least " << kNumRows << "/" << effective_batch_size << " = "
            << min_expected_calls;
  ASSERT_GE(actual_calls, min_expected_calls);
}

class PgIndexBackfillTestThrottled : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        Format("--ysql_index_backfill_rpc_timeout_ms=$0", kBackfillRpcDeadlineLargeMs));

    options->extra_tserver_flags.push_back("--ysql_prefetch_limit=100");
    options->extra_tserver_flags.push_back("--backfill_index_write_batch_size=100");
    options->extra_tserver_flags.push_back(
        Format("--backfill_index_rate_rows_per_sec=$0", kBackfillRateRowsPerSec));
    options->extra_tserver_flags.push_back(
        Format("--num_concurrent_backfills_allowed=$0", kNumConcurrentBackfills));
  }

 protected:
  const int kBackfillRateRowsPerSec = 100;
  const int kNumConcurrentBackfills = 1;
  const int kBackfillRpcDeadlineLargeMs = 10 * 60 * 1000;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestThrottled, ::testing::Bool());

// Set the backfill batch size and backfill rate
// Check that the time taken to backfill is no less than what is expected.
TEST_P(PgIndexBackfillTestThrottled, ThrottledBackfill) {
  constexpr int kNumRows = 10000;
  auto start_time = CoarseMonoClock::Now();
  TestLargeBackfill(kNumRows);
  auto end_time = CoarseMonoClock::Now();
  auto expected_time = MonoDelta::FromSeconds(
      kNumRows * 1.0 /
      (cluster_->num_tablet_servers() * kNumConcurrentBackfills * kBackfillRateRowsPerSec));
  ASSERT_GE(MonoDelta{end_time - start_time}, expected_time);

  // Expect only 1 call per tablet
  const size_t expected_calls = cluster_->num_tablet_servers() * kTabletsPerServer;
  auto actual_calls = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  ASSERT_EQ(actual_calls, expected_calls);

  auto avg_rpc_latency_usec = ASSERT_RESULT(AvgBackfillRpcLatencyInMicros(cluster_.get()));
  LOG(INFO) << "Avg backfill latency was " << avg_rpc_latency_usec << " us";
  ASSERT_LE(avg_rpc_latency_usec, kBackfillRpcDeadlineLargeMs * 1000);
}

class PgIndexBackfillTestDeadlines : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        Format("--ysql_index_backfill_rpc_timeout_ms=$0", kBackfillRpcDeadlineSmallMs));
    options->extra_master_flags.push_back(
        Format("--backfill_index_timeout_grace_margin_ms=$0", kBackfillRpcDeadlineSmallMs / 2));

    options->extra_tserver_flags.push_back("--ysql_prefetch_limit=100");
    options->extra_tserver_flags.push_back("--backfill_index_write_batch_size=100");
    options->extra_tserver_flags.push_back(
        Format("--backfill_index_rate_rows_per_sec=$0", kBackfillRateRowsPerSec));
    options->extra_tserver_flags.push_back(
        Format("--num_concurrent_backfills_allowed=$0", kNumConcurrentBackfills));
  }

 protected:
  // Scale by kTimeMultiplier so that under sanitizers, where a freshly forked PG backend can take
  // an extra second or two to reach ReadyForQuery (catalog cache list build, AcquireObjectLock
  // chain, etc.), the first backfill RPC on a fresh tserver does not blow this deadline and force
  // the test's avg_rpc_latency assertion to fail. The test still validates that backfill RPCs
  // respect a small deadline relative to the total backfill workload.
  const int kBackfillRpcDeadlineSmallMs = 10000 * kTimeMultiplier;
  const int kBackfillRateRowsPerSec = 100;
  const int kNumConcurrentBackfills = 1;
  const int kTabletsPerServer = 1;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestDeadlines, ::testing::Bool());

// Set the backfill batch size, backfill rate and a low timeout for backfill rpc.
// Ensure that the backfill is completed. And that the avg rpc latency is
// below what is set as the timeout.
TEST_P(PgIndexBackfillTestDeadlines, YB_DISABLE_TEST(BackfillRespectsDeadline)) {
  constexpr int kNumRows = 10000;
  TestLargeBackfill(kNumRows);

  const size_t num_tablets = cluster_->num_tablet_servers() * kTabletsPerServer;
  const size_t min_expected_calls = static_cast<size_t>(
      ceil(kNumRows / (kBackfillRpcDeadlineSmallMs * kBackfillRateRowsPerSec * 0.001)));
  ASSERT_GT(min_expected_calls, num_tablets);
  auto actual_calls = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  ASSERT_GE(actual_calls, num_tablets);
  ASSERT_GE(actual_calls, min_expected_calls);

  auto avg_rpc_latency_usec = ASSERT_RESULT(AvgBackfillRpcLatencyInMicros(cluster_.get()));
  LOG(INFO) << "Avg backfill latency was " << avg_rpc_latency_usec << " us";
  ASSERT_LE(avg_rpc_latency_usec, kBackfillRpcDeadlineSmallMs * 1000);
}

// Make sure that CREATE INDEX NONCONCURRENTLY doesn't use backfill.
TEST_P(PgIndexBackfillTest, Nonconcurrent) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kDatabaseName, kTableName));

  // To determine whether the index uses backfill or not, look at the table schema version before
  // and after.  We can't look at the DocDB index permissions because
  // - if backfill is skipped, index_permissions is unset, and the default value is
  //   INDEX_PERM_READ_WRITE_AND_DELETE
  // - if backfill is used, index_permissions is INDEX_PERM_READ_WRITE_AND_DELETE
  // - GetTableSchemaById offers no way to see whether the default value for index permissions is
  //   set
  std::shared_ptr<client::YBTableInfo> info = std::make_shared<client::YBTableInfo>();
  {
    Synchronizer sync;
    ASSERT_OK(client->GetTableSchemaById(table_id, info, sync.AsStatusCallback()));
    ASSERT_OK(sync.Wait());
  }
  ASSERT_EQ(info->schema.version(), 0);

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE INDEX NONCONCURRENTLY $0 ON $1 (i)",
      kIndexName,
      kTableName));

  // If the index used backfill, it would have incremented the table schema version by three:
  // - add index info with INDEX_PERM_DELETE_ONLY
  // - update to INDEX_PERM_DO_BACKFILL
  // - update to INDEX_PERM_READ_WRITE_AND_DELETE
  // If the index did not use backfill, it would have incremented the table schema version by one:
  // - add index info with no DocDB permission (default INDEX_PERM_READ_WRITE_AND_DELETE)
  // Expect that it did not use backfill.
  {
    Synchronizer sync;
    ASSERT_OK(client->GetTableSchemaById(table_id, info, sync.AsStatusCallback()));
    ASSERT_OK(sync.Wait());
  }
  ASSERT_EQ(info->schema.version(), 1);
}

class PgIndexBackfillTestSimultaneously : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        Format("--ysql_yb_index_state_flags_update_delay=$0",
               kIndexStateFlagsUpdateDelay.ToMilliseconds()));
  }
 protected:
#ifdef NDEBUG // release build; see issue #6238
  const MonoDelta kIndexStateFlagsUpdateDelay = 5s;
#else // NDEBUG
  const MonoDelta kIndexStateFlagsUpdateDelay = 1s;
#endif // NDEBUG
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillTestSimultaneously, ::testing::Bool());

// Test simultaneous CREATE INDEX.
TEST_P(PgIndexBackfillTestSimultaneously, CreateIndexSimultaneously) {
  const std::string query = Format("SELECT * FROM $0 WHERE i = $1", kTableName, 7);
  constexpr int kNumRows = 10;
  constexpr int kNumThreads = 5;
  int expected_schema_version = 0;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))",
      kTableName,
      kNumRows));

  std::array<Status, kNumThreads> statuses;
  for (int i = 0; i < kNumThreads; ++i) {
    thread_holder_.AddThreadFunctor([i, this, &statuses] {
      LOG(INFO) << "Begin thread " << i;
      // TODO (#19975): Enable read committed isolation
      PGConn create_conn = ASSERT_RESULT(SetDefaultTransactionIsolation(
          ConnectToDB(kDatabaseName), IsolationLevel::SNAPSHOT_ISOLATION));
      ASSERT_OK(create_conn.Execute("SET yb_user_ddls_preempt_auto_analyze=false"));
      if (EnableTableLocks()) {
        // When object locking is enabled, ShareUpdateExclusive lock on the parent rel in phase 1 of
        // create index would suceed for just one thread, and the rest would timeout. And the thread
        // that succeeded in phase 1 waits for other backends to get to the latest catalog version.
        // So early terminate the other waiting backends that would eventually fail anyways.
        ASSERT_OK(create_conn.Execute("SET lock_timeout='10s'"));
      }
      statuses[i] = MoveStatus(create_conn.ExecuteFormat(
          "CREATE INDEX $0 ON $1 (i)",
          kIndexName, kTableName));
    });
  }
  thread_holder_.JoinAll();

  LOG(INFO) << "Inspecting statuses";
  int num_ok = 0;
  ASSERT_EQ(statuses.size(), kNumThreads);
  for (const auto& status : statuses) {
    if (status.ok()) {
      num_ok++;
      LOG(INFO) << "got ok status";
      // Success index creations do three schema changes:
      // - add index with INDEX_PERM_WRITE_AND_DELETE
      // - transition to INDEX_PERM_DO_BACKFILL, then
      // - transition to success INDEX_PERM_READ_WRITE_AND_DELETE
      expected_schema_version += 3;
    } else {
      ASSERT_TRUE(status.IsNetworkError()) << status;
      const std::string msg = status.message().ToBuffer();
      const std::string relation_already_exists_msg = Format(
          "relation \"$0\" already exists", kIndexName);
      const auto allowed_msgs = {
          "canceling statement due to lock timeout"sv,
          SerializeAccessErrorMessageSubstring(),
          "Restart read required"sv,
          "Transaction aborted"sv,
          "Transaction metadata missing"sv,
          "Unknown transaction, could be recently aborted"sv,
          std::string_view(relation_already_exists_msg),
      };
      ASSERT_TRUE(HasSubstring(msg, allowed_msgs)) << status;
      LOG(INFO) << "ignoring conflict error: " << status.message().ToBuffer();
      if (msg.find("Restart read required") == std::string::npos &&
          msg.find(relation_already_exists_msg) == std::string::npos &&
          (!EnableTableLocks() ||
           msg.find("canceling statement due to lock timeout") == std::string::npos)) {
        // Failed index creations do two schema changes:
        // - add index with INDEX_PERM_WRITE_AND_DELETE
        // - remove index because of DDL transaction rollback ("Table transaction failed, deleting")
        expected_schema_version += 2;
      } else {
        // If the DocDB index was never created in the first place, it incurs no schema changes.
        // When table locks are enabled, if the backend hits the lock timeout, it implies that the
        // backend failed to acquire the relevant locks in the first phase itself, and that another
        // index creation went through.
      }
    }
  }
  ASSERT_EQ(num_ok, 1) << "only one CREATE INDEX should succeed";

  LOG(INFO) << "Checking postgres schema";
  {
    // Check number of indexes.
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<std::string>(
                Format("SELECT indexname FROM pg_indexes WHERE tablename = '$0'", kTableName))),
              kIndexName);

    // Check whether index is public using index scan.
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  }
  LOG(INFO) << "Checking DocDB schema";
  std::vector<TableId> orphaned_docdb_index_ids;
  {
    auto client = ASSERT_RESULT(cluster_->CreateClient());
    const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
        client.get(), kDatabaseName, kTableName));
    std::shared_ptr<client::YBTableInfo> table_info = std::make_shared<client::YBTableInfo>();
    Synchronizer sync;
    ASSERT_OK(client->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
    ASSERT_OK(sync.Wait());

    // Check number of DocDB indexes.  Normally, failed indexes should be cleaned up ("Table
    // transaction failed, deleting"), but in the event of an unexpected issue, they may not be.
    // (Not necessarily a fatal issue because the postgres schema is good.)
    auto num_docdb_indexes = table_info->index_map.size();
    if (num_docdb_indexes > 1) {
      LOG(INFO) << "found " << num_docdb_indexes << " DocDB indexes";
      // These failed indexes not getting rolled back mean one less schema change each.  Therefore,
      // adjust the expected schema version.
      auto num_failed_docdb_indexes = num_docdb_indexes - 1;
      expected_schema_version -= num_failed_docdb_indexes;
    }

    // Check index permissions.  Also collect orphaned DocDB indexes.
    int num_rwd = 0;
    for (const auto& pair : table_info->index_map) {
      VLOG(1) << "table id: " << pair.first;
      IndexPermissions perm = pair.second.index_permissions();
      if (perm == IndexPermissions::INDEX_PERM_READ_WRITE_AND_DELETE) {
        num_rwd++;
      } else {
        ASSERT_EQ(perm, IndexPermissions::INDEX_PERM_WRITE_AND_DELETE);
        orphaned_docdb_index_ids.emplace_back(pair.first);
      }
    }
    ASSERT_EQ(num_rwd, 1)
        << "found " << num_rwd << " fully created (readable) DocDB indexes: expected " << 1;

    // Check schema version.
    ASSERT_EQ(table_info->schema.version(), expected_schema_version)
        << "got indexed table schema version " << table_info->schema.version()
        << ": expected " << expected_schema_version;
    // At least one index must have tried to create but gotten aborted, resulting in +1 or +2
    // catalog version bump.  The 2 below is for the successfully created index.
    ASSERT_GT(expected_schema_version, 2);
  }

  LOG(INFO) << "Checking if index still works";
  {
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(query)), 7);
  }
}

// Make sure that backfill works in a tablegroup.
TEST_P(PgIndexBackfillTest, Tablegroup) {
  const std::string kTablegroupName = "test_tgroup";
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLEGROUP $0", kTablegroupName));

  TestSimpleBackfill(Format("TABLEGROUP $0", kTablegroupName));
}

// Test that retain_delete_markers is properly set after index backfill.
TEST_P(PgIndexBackfillTest, RetainDeleteMarkers) {
  TestRetainDeleteMarkers(kDatabaseName);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/19731.
TEST_P(PgIndexBackfillTest, RetainDeleteMarkersRecovery) {
  TestRetainDeleteMarkersRecovery(kDatabaseName, false /* use_multiple_requests */);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/19731.
TEST_P(PgIndexBackfillTest, RetainDeleteMarkersRecoveryViaSeveralRequests) {
  TestRetainDeleteMarkersRecovery(kDatabaseName, true /* use_multiple_requests */);
}

// Override the index backfill test to do alter slowly.
class PgIndexBackfillAlterSlowly : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--TEST_alter_schema_delay_ms=10000");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillAlterSlowly, ::testing::Bool());

// Test whether IsCreateTableDone works when creating an index with backfill enabled.  See issue
// #6234.
TEST_P(PgIndexBackfillAlterSlowly, IsCreateTableDone) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName));
}

// Override the index backfill test to have different HBA config:
// 1. if any user tries to access the authdb database, enforce md5 auth
// 2. if the postgres user tries to access the yugabyte database, allow it
// 3. if the yugabyte user tries to access the yugabyte database, allow it
// 4. otherwise, disallow it
class PgIndexBackfillAuth : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    // SetUp waits for LISTEN/NOTIFY bootstrap by connecting to yb_system as postgres, so allow
    // that connection. This test does not exercise the yb_system rule.
    options->extra_tserver_flags.push_back(Format(
        "--ysql_hba_conf="
        "host $0 all all md5,"
        "host $1 postgres all trust,"
        "host $1 yugabyte all trust,"
        "host $2 postgres all trust",
        kAuthDbName,
        kDatabaseName,
        master::kYbSystemDbName));
  }

  const std::string kAuthDbName = "authdb";
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillAuth, ::testing::Bool());

// Test backfill on clusters where the yugabyte role has authentication enabled.
TEST_P(PgIndexBackfillAuth, Auth) {
  LOG(INFO) << "create " << this->kAuthDbName << " database";
  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0", this->kAuthDbName));

  LOG(INFO) << "backfill table on " << this->kAuthDbName << " database";
  {
    auto auth_conn = ASSERT_RESULT(PGConnBuilder({
        .host = pg_ts->bind_host(),
        .port = pg_ts->ysql_port(),
        .dbname = this->kAuthDbName,
        .user = "yugabyte",
        .password = "yugabyte"
    }).Connect());
    ASSERT_OK(auth_conn.ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
    ASSERT_OK(auth_conn.ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName));
  }
}

// Override the index backfill test to have HBA config with local trust:
// 1. if any user tries to connect over ip, trust
// 2. if any user tries to connect over unix-domain socket, trust
class PgIndexBackfillLocalTrust : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    // The yb_system rule is not under test; see PgIndexBackfillAuth.
    options->extra_tserver_flags.push_back(Format(
        "--ysql_hba_conf="
        "host $0 all all trust,"
        "local $0 all trust,"
        "host $1 postgres all trust",
        kDatabaseName,
        master::kYbSystemDbName));
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillLocalTrust, ::testing::Bool());

// Make sure backfill works when there exists user-defined HBA configuration with "local".
// This is for issue (#7705).
TEST_P(PgIndexBackfillLocalTrust, LocalTrustSimple) {
  TestSimpleBackfill();
}

// Override the index backfill test to disable transparent retries on cache version mismatch.
class PgIndexBackfillNoRetry : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--TEST_ysql_disable_transparent_cache_refresh_retry=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillNoRetry, ::testing::Bool());

TEST_P(PgIndexBackfillNoRetry, DropNoRetry) {
  constexpr int kNumRows = 5;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), generate_series(11, 10 + $1))",
      kTableName,
      kNumRows));

  // Create index.
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));

  // Update the table cache entry for the indexed table.
  ASSERT_OK(conn_->FetchFormat("SELECT * FROM $0", kTableName));

  // Drop index.
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

  // Ensure that there is no schema version mismatch for the indexed table.  This is because the
  // above `DROP INDEX` should have invalidated the corresponding table cache entry.  (There also
  // should be no catalog version mismatch because it is updated for the same session after DDL.)
  ASSERT_OK(conn_->FetchFormat("SELECT * FROM $0", kTableName));
}

class PgIndexBackfillGinStress : public PgIndexBackfillTest {
 public:
  int GetNumMasters() const override {
    return 1;
  }

  int GetNumTabletServers() const override {
    return 1;
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--index_backfill_rpc_max_retries=0");
    options->replication_factor = 1;
    options->extra_tserver_flags.push_back("--enable_automatic_tablet_splitting=false");
    options->extra_tserver_flags.push_back("--ysql_num_tablets=1");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillGinStress, ::testing::Bool());

TEST_P(PgIndexBackfillGinStress, YB_LINUX_RELEASE_ONLY_TEST(GinStress)) {
  // Note: too high numbers error with issue #13825 or #21114.
  constexpr auto kNumIndexRowsPerTableRow = 10000;
  constexpr auto kNumRows = 1000;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int[])", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(R"#(
      INSERT INTO $0
          SELECT (SELECT ARRAY(SELECT floor(random() * 100000) FROM generate_series(1, $1)))
          FROM generate_series(1, $2)
      )#",
      kTableName, kNumIndexRowsPerTableRow, kNumRows));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 USING ybgin (a)", kIndexName, kTableName));
}

// SKIP_ALL jobs, selected through the master-side override (the production selector is
// hardcoded to CHECK_ALL).
class PgIndexBackfillSkipAllRaftOrdering : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_ysql_index_backfill_unique_check_mode=skip_all");
    // Run the tserver's generation-registry backstop constantly: any drift it repairs is a
    // DFATAL, so the activation / release / split / failover churn across these fixtures
    // doubles as a check that the registry is exact.
    options->extra_tserver_flags.push_back(
        "--index_backfill_generation_registry_reconcile_interval_sec=1");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSkipAllRaftOrdering, ::testing::Bool());

// A clean SKIP_ALL build over multiple source tablets funneling into one index tablet: the
// index is usable afterwards, index reads return correct results, and foreground uniqueness
// enforcement still rejects duplicates through the completed index.
TEST_P(PgIndexBackfillSkipAllRaftOrdering, UniqueIndexBackfillAndForegroundCheck) {
  constexpr auto kNumRows = 800;
  constexpr auto kNumSourceTablets = 8;
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (a int, b int, PRIMARY KEY (a ASC)) $1", kTableName,
      GenerateSplitClause(kNumRows, kNumSourceTablets)));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_EQ(
      kNumRows / 2,
      ASSERT_RESULT(conn_->FetchRow<int32_t>(
          Format("SELECT a FROM $0 WHERE b = $1", kTableName, kNumRows / 2))));

  const auto status = conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES ($1, 1)", kTableName, kNumRows + 1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "duplicate key");
}

// The master-side job mode never travels with the write. The index tablet derives SKIP_ALL from
// the active generation whose table and backfill read time match this batch: pre-existing
// duplicates therefore pass the backfill at this layer (verification lands later), while a
// foreground duplicate through the completed index is still rejected.
TEST_P(PgIndexBackfillSkipAllRaftOrdering, ActiveGenerationDerivesSkipAllWriteMode) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1), (2, 1)", kTableName));
  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);
  // Reaching verification (instead of the foreground "duplicate key" check) proves the active
  // generation made the tablet skip the per-row checks; fail-closed publication then rejects it.
  ASSERT_STR_CONTAINS(
      status.message().ToBuffer(), "verification did not pass: VERIFY_VIOLATION");
}

class PgIndexBackfillGenerationReadTimeMismatch : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_index_backfill_generation_read_ht_delta_usec=1");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillGenerationReadTimeMismatch, ::testing::Bool());

// A generation for another read time does not own this batch. It remains unmarked and runs the
// existing forward/backward uniqueness checks, so the duplicate fails the build.
TEST_P(PgIndexBackfillGenerationReadTimeMismatch, DifferentReadTimeFallsBackToCheckAll) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1), (2, 1)", kTableName));

  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "duplicate");
}

class PgIndexBackfillRaftOrderingActivation : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--TEST_log_backfill_write_id_validation=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillRaftOrderingActivation, ::testing::Bool());

// The marked path is actually exercised, not just tolerated: a generation-owned backfill write
// must reach TabletPeer::CheckReplicateAllowed with the marker set. Guards against the derivation
// silently degrading to unmarked fixed-hybrid-time writes, which index reads alone would not
// detect.
TEST_P(PgIndexBackfillRaftOrderingActivation, MarkerReachesRaftIndexValidation) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  LogWaiter log_waiter(
      tserver_daemons, "TEST: validating marked backfill write with Raft OpId");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));
}

// The master activates the ordering generation on the index tablets before launching backfill
// chunks and releases it in the terminal funnel -- both observable as replicated
// ChangeMetadataOperations applying on the tservers.
TEST_P(PgIndexBackfillSkipAllRaftOrdering, OrderingGenerationActivatedAndReleased) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  // An ExternalDaemon holds a single log listener, so the two waiters must watch different
  // daemons: the master logs the activation fan-out, the tservers log the release applying.
  auto activation_waiter =
      cluster_->GetMasterLogWaiter("Activating index-backfill ordering generation on");
  LogWaiter release_waiter(
      tserver_daemons, "Releasing index-backfill ordering generation");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 100) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  ASSERT_OK(activation_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));
  // The release is fire-and-forget from the terminal funnel, so it may land shortly after
  // CREATE INDEX returns.
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

class PgIndexBackfillSkipAllActivationFailure : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--TEST_fail_index_backfill_ordering_generation_update=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSkipAllActivationFailure, ::testing::Bool());

// Partial activation fails the job before any backfill write: CREATE INDEX errors cleanly
// (no hang, no crash) and the base table remains fully usable.
TEST_P(PgIndexBackfillSkipAllActivationFailure, ActivationFailureFailsCreateIndexCleanly) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));

  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);

  // The base table is unaffected; the failed (invalid) index can be dropped.
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (2, 2)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (3, 3)", kTableName));
}

// Override the index backfill test to have slower backfill-related operations
class PgIndexBackfillSlow : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(Format(
        "--TEST_slowdown_backfill_alter_table_rpcs_ms=$0",
        kBackfillAlterTableDelay.ToMilliseconds()));
    options->extra_tserver_flags.push_back(Format(
        "--ysql_yb_index_state_flags_update_delay=$0",
        kIndexStateFlagsUpdateDelay.ToMilliseconds()));
    options->extra_tserver_flags.push_back(Format(
        "--TEST_slowdown_backfill_by_ms=$0",
        kBackfillDelay.ToMilliseconds()));
  }

 protected:
  // gflag delay times.
  const MonoDelta kBackfillAlterTableDelay = 0s;
  const MonoDelta kBackfillDelay = RegularBuildVsSanitizers(3s, 7s);
  const MonoDelta kIndexStateFlagsUpdateDelay = RegularBuildVsDebugVsSanitizers(3s, 5s, 7s);
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSlow, ::testing::Bool());

class PgIndexBackfillBlockDoBackfill : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--TEST_block_do_backfill=true");
  }

 protected:
  Status WaitForBackfillSafeTime(const client::YBTableName& table_name) {
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    const std::string table_id = VERIFY_RESULT(
        GetTableIdByTableName(client.get(), table_name.namespace_name(), table_name.table_name()));
    RETURN_NOT_OK(WaitForBackfillSafeTimeOn(
        cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>(), table_id));
    return Status::OK();
  }

  // Helper: delete and re-insert the same indexed value after backfill safe time.
  // When use_single_txn is true, the DELETE and INSERT happen in a single transaction
  // (same commit HT, different write_ids). Otherwise they are separate statements
  // (different HTs).
  void TestDeleteAndInsertSameValue(bool use_single_txn);
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillBlockDoBackfill, ::testing::Bool());

// The tserver-side backstop for a release the master never delivers: the metadata validator
// re-validates tablets whose ordering generation has been active longer than the re-check
// age, asks the master for the index's backfill status (bypassing its cache), and releases the
// generation once the backfill is confirmed complete. Hold the master in the funnel before the
// release so the generation is genuinely stranded, and expect every replica to release it on
// its own within a few validation periods.
class PgIndexBackfillSkipAllStrandedRelease : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_pause_index_backfill_ordering_generation_release=true");
    options->extra_tserver_flags.push_back(
        "--tablet_validator_retain_delete_markers_validation_period_sec=1");
    options->extra_tserver_flags.push_back(
        "--tablet_validator_index_backfill_generation_recheck_sec=1");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSkipAllStrandedRelease, ::testing::Bool());

TEST_P(PgIndexBackfillSkipAllStrandedRelease, ValidatorReleasesStrandedGeneration) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));

  std::vector<ExternalDaemon*> tservers;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tservers.push_back(tserver);
  }
  LogWaiter validator_release_waiter(
      tservers, "releasing index-backfill ordering generation for");

  // CREATE INDEX returns once the permissions are READ_WRITE_AND_DELETE; the master then sits
  // paused before the release, leaving every replica's generation active.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  ASSERT_OK(validator_release_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));

  // Let the paused master finish: its release lands on already-released tablets (idempotent)
  // and the job is cleared.
  auto release_waiter =
      cluster_->GetMasterLogWaiter("Ordering generation released on all index tablets");
  ASSERT_OK(cluster_->SetFlagOnMasters(
      "TEST_pause_index_backfill_ordering_generation_release", "false"));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Index-tablet splitting stays enabled while marked backfill writes are flowing: split children
// continue the parent's Raft sequence and inherit the ordering generation, so per-key write-ID
// uniqueness survives the split and the children accept marked writes under the inherited
// record. Only the verification scan (a later part) needs a stable tablet set.
class PgIndexBackfillSkipAllSlowBuild : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    // Throttle the build to ~20 rows/s in batches of 10: a multi-second window of continuous
    // marked writes to split into.
    options->extra_tserver_flags.push_back("--backfill_index_write_batch_size=10");
    options->extra_tserver_flags.push_back("--backfill_index_rate_rows_per_sec=20");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSkipAllSlowBuild, ::testing::Bool());

TEST_P(PgIndexBackfillSkipAllSlowBuild, SplitAllowedDuringBackfill) {
  // The rate limit is per indexed tablet: one base tablet makes 400 rows at 20 rows/s a
  // ~20 s window of marked writes.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (a int PRIMARY KEY, b int) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 400) g", kTableName));

  // One log listener per daemon: scope the waiters so they never overlap.
  {
    auto activation_waiter =
        cluster_->GetMasterLogWaiter("Ordering generation active on all index tablets");
    thread_holder_.AddThreadFunctor([this] {
      auto create_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(create_conn.ExecuteFormat(
          "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
    });
    ASSERT_OK(activation_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  }
  auto release_waiter =
      cluster_->GetMasterLogWaiter("Ordering generation released on all index tablets");

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto index_table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseName, kIndexName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(client->GetTabletsFromTableId(index_table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  const auto parent_tablet_id = tablets.Get(0).tablet_id();

  // Marked writes are flowing (the generation is active and the build is throttled). Let a
  // few seconds of them land, flush so the split has SST data for a middle key, then split
  // through the master: no fence refuses it.
  SleepFor(MonoDelta::FromSeconds(5) * kTimeMultiplier);
  ASSERT_OK(cluster_->CallYbAdmin(
      {"flush_table", Format("ysql.$0", kDatabaseName), kIndexName, "30"}));
  {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>();
    master::SplitTabletRequestPB req;
    req.set_tablet_id(parent_tablet_id);
    master::SplitTabletResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
    ASSERT_OK(proxy.SplitTablet(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << StatusFromPB(resp.error().status());
  }
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        google::protobuf::RepeatedPtrField<master::TabletLocationsPB> current;
        RETURN_NOT_OK(client->GetTabletsFromTableId(index_table_id, 0, &current));
        if (current.size() != 2) {
          return false;
        }
        for (const auto& tablet : current) {
          if (tablet.tablet_id() == parent_tablet_id) {
            return false;
          }
        }
        return true;
      },
      MonoDelta::FromSeconds(120) * kTimeMultiplier, "index tablet to split during backfill"));

  // The build finishes against the children and the index is consistent; release reaches
  // every child (the parent is retired, which counts as released).
  thread_holder_.JoinAll();
  ASSERT_OK(CheckIndexConsistency(kIndexName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
}

// End-to-end fixture for the deferred uniqueness verification scan: SKIP_ALL builds with the
// terminal release held open, so the ordering generation is still active when the test runs
// the VerifyUniqueIndexTablet RPC against an index built by the real backfill path.
class PgIndexBackfillVerifier : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_block_index_backfill_ordering_generation_release=true");
    // This fixture drives the verification RPC itself, including over builds with duplicates
    // that the default-on fail-closed gate would refuse to publish.
    options->extra_master_flags.push_back(
        "--ysql_index_backfill_fail_closed_verification=false");
    // The pgwrapper base fixture zeroes history retention. The index tablets' window history
    // is now held by the generation's retention barrier (the read fence), but the *base*
    // table's backfill reads still depend on general retention until the source-side pin
    // (#32565) exists upstream -- keep the override for the base table's sake.
    options->extra_tserver_flags.push_back("--timestamp_history_retention_interval_sec=900");
  }

 protected:
  // Runs the verification scan over the (single-tablet) index through the leader's admin
  // proxy: window = [birth_time from the master's backfill status, now].
  Result<tserver::VerifyUniqueIndexTabletResponsePB> VerifyIndexTablet(
      const std::string& index_name,
      const std::function<void(tserver::VerifyUniqueIndexTabletRequestPB*)>& mutate_req = {}) {
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    const auto index_table_id = VERIFY_RESULT(
        GetTableIdByTableName(client.get(), kDatabaseName, index_name));

    const auto backfill_status = VERIFY_RESULT(client->GetBackfillStatus({index_table_id}));
    SCHECK_EQ(backfill_status.index_status_size(), 1, IllegalState, "expected one index status");
    const auto& index_status = backfill_status.index_status(0);
    SCHECK(!index_status.has_error(), IllegalState, "backfill status error");
    SCHECK(index_status.has_birth_time(), IllegalState, "backfill status without birth_time");
    const HybridTime backfill_read_ht(index_status.birth_time());

    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(client->GetTabletsFromTableId(index_table_id, 0, &tablets));
    SCHECK_EQ(tablets.size(), 1, IllegalState, "expected a single index tablet");
    const auto& locations = tablets.Get(0);
    std::string leader_uuid;
    for (const auto& replica : locations.replicas()) {
      if (replica.role() == PeerRole::LEADER) {
        leader_uuid = replica.ts_info().permanent_uuid();
      }
    }
    SCHECK(!leader_uuid.empty(), IllegalState, "index tablet has no leader");
    ExternalTabletServer* leader_ts = nullptr;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      if (cluster_->tablet_server(i)->uuid() == leader_uuid) {
        leader_ts = cluster_->tablet_server(i);
      }
    }
    SCHECK_NOTNULL(leader_ts);

    tserver::VerifyUniqueIndexTabletRequestPB req;
    req.set_dest_uuid(leader_uuid);
    req.set_tablet_id(locations.tablet_id());
    req.set_backfill_read_ht(backfill_read_ht.ToUint64());
    const auto now_micros = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    req.set_verify_upper_ht(HybridTime::FromMicros(now_micros).ToUint64());
    req.set_index_table_id(index_table_id);
    // No generation_base_op_index by default: tests accept any active generation for this
    // index table (the coordinator omits it too -- bases are per-tablet).
    if (mutate_req) {
      mutate_req(&req);
    }

    tserver::VerifyUniqueIndexTabletResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
    auto proxy = cluster_->GetProxy<tserver::TabletServerAdminServiceProxy>(leader_ts);
    RETURN_NOT_OK(proxy.VerifyUniqueIndexTablet(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return resp;
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillVerifier, ::testing::Bool());

// M2 of the verifier-core review: the verifier must run against a tablet built by the real
// SKIP_ALL backfill plus real foreground DML, not hand-built records. Clean build, then
// inserts, deletes, and non-key updates through the live index -- all Clean.
TEST_P(PgIndexBackfillVerifier, CleanBuildWithForegroundDml) {
  constexpr auto kNumRows = 200;
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (a int, b int, c int, PRIMARY KEY (a ASC)) $1", kTableName,
      GenerateSplitClause(kNumRows, /* num_tablets= */ 4)));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g, g FROM generate_series(1, $1) g", kTableName, kNumRows));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) INCLUDE (c) SPLIT INTO 1 TABLETS", kIndexName,
      kTableName));

  // Foreground DML through the completed (still generation-held) index: new rows, a delete
  // plus re-insert of the same indexed value from a different base row, and an
  // INCLUDE-column-only update.
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g, g FROM generate_series($1, $2) g", kTableName, kNumRows + 1,
      kNumRows + 50));
  ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE a = 7", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (7000, 7, 7)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET c = c + 1 WHERE a = 8", kTableName));

  const auto resp = ASSERT_RESULT(VerifyIndexTablet(kIndexName));
  ASSERT_EQ(tserver::VerifyUniqueIndexTabletResponsePB::CLEAN, resp.outcome())
      << resp.ShortDebugString();
  ASSERT_GT(resp.dockey_groups_scanned(), 0);
  ASSERT_FALSE(resp.has_resume_key());
}

// The named regression from the design document: a live PK update after the backfill read
// time rewrites ybidxbasectid in place; legal PK updates shall not be reported. Default
// flags exercise the standalone-column physical shape.
TEST_P(PgIndexBackfillVerifier, PkUpdateAcrossBackfillBoundaryIsClean) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  // PK update: the base row's ctid changes while the index key value stays; the index entry's
  // ybidxbasectid is reassigned in place (no tombstone).
  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET a = a + 1000 WHERE b <= 10", kTableName));

  const auto resp = ASSERT_RESULT(VerifyIndexTablet(kIndexName));
  ASSERT_EQ(tserver::VerifyUniqueIndexTabletResponsePB::CLEAN, resp.outcome())
      << resp.ShortDebugString();
}

// The detection case the whole feature exists for: duplicates that pre-existed the SKIP_ALL
// build (which therefore succeeded) are found by the verification scan.
TEST_P(PgIndexBackfillVerifier, DetectsPreexistingDuplicates) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 20) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 5)", kTableName));  // dup b = 5.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  const auto resp = ASSERT_RESULT(VerifyIndexTablet(kIndexName));
  ASSERT_EQ(tserver::VerifyUniqueIndexTabletResponsePB::VIOLATION, resp.outcome())
      << resp.ShortDebugString();
  ASSERT_FALSE(resp.reason().empty());
}

// The packed-update physical shape of the PK-update regression (pack_full_row_update + mark:
// the index entry's reassignment arrives as a packed V2 row with kIsUpdateFlag).
class PgIndexBackfillVerifierPackedUpdate : public PgIndexBackfillVerifier {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillVerifier::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_enable_packed_row=true");
    options->extra_tserver_flags.push_back("--ysql_enable_pack_full_row_update=true");
    options->extra_tserver_flags.push_back("--ysql_mark_update_packed_row=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillVerifierPackedUpdate, ::testing::Bool());

TEST_P(PgIndexBackfillVerifierPackedUpdate, PkUpdateAcrossBackfillBoundaryIsClean) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET a = a + 1000 WHERE b <= 10", kTableName));

  const auto resp = ASSERT_RESULT(VerifyIndexTablet(kIndexName));
  ASSERT_EQ(tserver::VerifyUniqueIndexTabletResponsePB::CLEAN, resp.outcome())
      << resp.ShortDebugString();
}

// Without the release held open, the funnel releases the generation when the build completes;
// a late verification RPC must fail cleanly rather than scan against nothing.
class PgIndexBackfillVerifierReleased : public PgIndexBackfillVerifier {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillVerifier::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_block_index_backfill_ordering_generation_release=false");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillVerifierReleased, ::testing::Bool());

TEST_P(PgIndexBackfillVerifierReleased, VerifyAfterReleaseFailsCleanly) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  LogWaiter release_waiter(
      tserver_daemons, "Releasing index-backfill ordering generation");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));

  const auto result = VerifyIndexTablet(kIndexName);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "ordering generation");
}

// Retention-barrier gauges under the production lifecycle: held while the generation is
// active.
// Precise age semantics are pinned by the fixed-hybrid-time itest; this checks the
// end-to-end wiring from the real activation path.
TEST_P(PgIndexBackfillVerifier, RetentionBarrierMetricsReflectHeldGeneration) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  // Release is blocked, so every replica of the index tablet keeps its generation: each
  // tserver must report the held tablet, with a positive barrier age (the barrier derives
  // from the backfill read time, which is necessarily in the past by build completion).
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    auto* ts = cluster_->tablet_server(i);
    ASSERT_OK(WaitFor(
        [ts]() -> Result<bool> {
          return VERIFY_RESULT(ts->GetMetric<int64>(
              "server", "yb.tabletserver", "ts_index_backfill_retention_barrier_tablets",
              "value")) >= 1;
        },
        MonoDelta::FromSeconds(15) * kTimeMultiplier,
        Format("tserver $0 to report a barrier-held tablet", i)));
    ASSERT_GT(
        ASSERT_RESULT(ts->GetMetric<int64>(
            "server", "yb.tabletserver", "ts_index_backfill_oldest_retention_barrier_age_ms",
            "value")),
        0);
  }
}

namespace {

struct DowngradeSafetyCounts {
  uint32_t active_generation_tablets = 0;
  uint32_t unflushed_marked_wal_tablets = 0;
};

// Sums CheckIndexBackfillDowngradeSafety over every tserver: tablets still holding an active
// ordering generation, and released tablets whose marked WAL entries are not yet below the
// regular-DB flushed frontier. Both must be zero before a downgrade can be safe.
Result<DowngradeSafetyCounts> ProbeIndexBackfillDowngradeSafety(ExternalMiniCluster* cluster) {
  DowngradeSafetyCounts totals;
  for (size_t i = 0; i < cluster->num_tablet_servers(); ++i) {
    auto* ts = cluster->tablet_server(i);
    auto proxy = cluster->GetProxy<tserver::TabletServerAdminServiceProxy>(ts);
    tserver::CheckIndexBackfillDowngradeSafetyRequestPB req;
    req.set_dest_uuid(ts->uuid());
    tserver::CheckIndexBackfillDowngradeSafetyResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
    RETURN_NOT_OK(proxy.CheckIndexBackfillDowngradeSafety(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    totals.active_generation_tablets += resp.active_generation_tablets();
    totals.unflushed_marked_wal_tablets += resp.unflushed_marked_wal_tablets();
  }
  return totals;
}

}  // namespace

// While any replica still holds an active ordering generation, the probe reports it: its
// marked WAL entries would replay divergently on an older binary.
TEST_P(PgIndexBackfillVerifier, DowngradeSafetyProbeReportsHeldGenerations) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  // The fixture blocks the funnel's release: generations are held on every replica.
  const auto counts = ASSERT_RESULT(ProbeIndexBackfillDowngradeSafety(cluster_.get()));
  ASSERT_GT(counts.active_generation_tablets, 0);
}

// After the terminal funnel releases the generations and the release-triggered flush pushes
// the marked writes below the flushed frontier, the probe converges to zero on both counts.
TEST_P(PgIndexBackfillVerifierReleased, DowngradeSafetyProbeClearsAfterRelease) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  LogWaiter release_waiter(
      tserver_daemons, "Releasing index-backfill ordering generation");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));

  // The release flush converges within seconds.
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        const auto counts = VERIFY_RESULT(ProbeIndexBackfillDowngradeSafety(cluster_.get()));
        LOG(INFO) << "Downgrade-safety probe: active=" << counts.active_generation_tablets
                  << " unflushed=" << counts.unflushed_marked_wal_tablets;
        return counts.active_generation_tablets == 0 &&
               counts.unflushed_marked_wal_tablets == 0;
      },
      MonoDelta::FromSeconds(60) * kTimeMultiplier, "downgrade-safety probe to clear"));
}

// The unflushed-marked-WAL arm, deterministically: with the release-triggered flush
// disabled, released tablets keep their marked writes above the flushed frontier and the
// probe must keep reporting them even though no generation is active any more.
class PgIndexBackfillVerifierReleasedNoFlush : public PgIndexBackfillVerifierReleased {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillVerifierReleased::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--TEST_skip_index_backfill_generation_release_flush=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillVerifierReleasedNoFlush, ::testing::Bool());

TEST_P(PgIndexBackfillVerifierReleasedNoFlush, DowngradeSafetyProbeReportsUnflushedMarkedWal) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  LogWaiter release_waiter(
      tserver_daemons, "Releasing index-backfill ordering generation");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));

  // Release is replicated; give every replica a moment to apply it before asserting that the
  // remaining signal is the unflushed WAL, not a still-active generation.
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        const auto counts = VERIFY_RESULT(ProbeIndexBackfillDowngradeSafety(cluster_.get()));
        return counts.active_generation_tablets == 0;
      },
      MonoDelta::FromSeconds(30) * kTimeMultiplier, "generations to release on every replica"));
  const auto counts = ASSERT_RESULT(ProbeIndexBackfillDowngradeSafety(cluster_.get()));
  ASSERT_EQ(counts.active_generation_tablets, 0);
  ASSERT_GT(counts.unflushed_marked_wal_tablets, 0);
}

TEST_P(PgIndexBackfillVerifierReleased, RetentionBarrierMetricsClearOnRelease) {
  std::vector<ExternalDaemon*> tserver_daemons;
  for (auto* tserver : cluster_->tserver_daemons()) {
    tserver_daemons.push_back(tserver);
  }
  LogWaiter release_waiter(
      tserver_daemons, "Releasing index-backfill ordering generation");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(30) * kTimeMultiplier));

  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    auto* ts = cluster_->tablet_server(i);
    ASSERT_OK(WaitFor(
        [ts]() -> Result<bool> {
          return VERIFY_RESULT(ts->GetMetric<int64>(
              "server", "yb.tabletserver", "ts_index_backfill_retention_barrier_tablets",
              "value")) == 0;
        },
        MonoDelta::FromSeconds(15) * kTimeMultiplier,
        Format("tserver $0 barrier-tablet gauge to clear", i)));
  }
}

// Generation-reference mismatches fail cleanly without scanning.
TEST_P(PgIndexBackfillVerifier, GenerationMismatchFailsCleanly) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  const auto table_mismatch = VerifyIndexTablet(
      kIndexName, [](tserver::VerifyUniqueIndexTabletRequestPB* req) {
        req->set_index_table_id("not-the-generation-owner");
      });
  ASSERT_NOK(table_mismatch);
  ASSERT_STR_CONTAINS(table_mismatch.status().ToString(), "different index table");

  const auto base_mismatch = VerifyIndexTablet(
      kIndexName, [](tserver::VerifyUniqueIndexTabletRequestPB* req) {
        req->set_generation_base_op_index(std::numeric_limits<int64_t>::max());
      });
  ASSERT_NOK(base_mismatch);
  ASSERT_STR_CONTAINS(base_mismatch.status().ToString(), "different base");

  // A window that begins one microsecond after the generation's backfill read time describes
  // writes the generation did not own.
  const auto read_time_mismatch = VerifyIndexTablet(
      kIndexName, [](tserver::VerifyUniqueIndexTabletRequestPB* req) {
        req->set_backfill_read_ht(
            HybridTime(req->backfill_read_ht()).AddMicroseconds(1).ToUint64());
      });
  ASSERT_NOK(read_time_mismatch);
  ASSERT_STR_CONTAINS(
      read_time_mismatch.status().ToString(),
      "does not begin at the active ordering generation's backfill read time");
}

// Shadow verification: the coordinator runs the scan observationally after a SKIP_ALL build,
// records the outcome durably, and never gates publication.
class PgIndexBackfillShadowVerification : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--ysql_index_backfill_shadow_verification=true");
    // Observational mode is an explicit opt-out of the (default-on) fail-closed gate.
    options->extra_master_flags.push_back(
        "--ysql_index_backfill_fail_closed_verification=false");
    options->extra_tserver_flags.push_back("--timestamp_history_retention_interval_sec=900");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillShadowVerification, ::testing::Bool());

TEST_P(PgIndexBackfillShadowVerification, CleanOutcomeRecordedMultiTablet) {
  auto clean_waiter = cluster_->GetMasterLogWaiter(": VERIFY_CLEAN");

  constexpr auto kNumRows = 300;
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (a int, b int, PRIMARY KEY (a ASC)) $1", kTableName,
      GenerateSplitClause(kNumRows, /* num_tablets= */ 4)));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));
  // Multiple index tablets: the coordinator fans out and joins per tablet.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 3 TABLETS", kIndexName, kTableName));

  ASSERT_OK(clean_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));

  // Master-side observability: the per-index outcome counter and the scan accounting
  // aggregated from the per-tablet responses. Exactly one job with one unique index and no
  // failover ran, so the outcome counter is exact -- this would catch a double-count.
  auto* master = cluster_->GetLeaderMaster();
  ASSERT_EQ(1, ASSERT_RESULT(master->GetMetric<int64>(
      &METRIC_ENTITY_cluster, nullptr, &METRIC_unique_index_verification_outcome_clean,
      "value")));
  ASSERT_GT(ASSERT_RESULT(master->GetMetric<int64>(
      &METRIC_ENTITY_cluster, nullptr, &METRIC_unique_index_verification_versions_scanned,
      "value")), 0);
}

TEST_P(PgIndexBackfillShadowVerification, ViolationRecordedButDoesNotBlockPublication) {
  auto violation_waiter = cluster_->GetMasterLogWaiter("NOT CLEAN: VERIFY_VIOLATION");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 20) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 5)", kTableName));  // dup b = 5.

  // Shadow semantics: the build still succeeds and the index is published; the violation is
  // recorded and logged. The fail-closed gate is a later part.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(violation_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));

  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_RESULT(conn_->FetchRow<int32_t>(
      Format("SELECT a FROM $0 WHERE b = 3", kTableName)));
}

// L1 pagination pass-through: one DocKey group per RPC forces the coordinator through the
// resume-key path on every tablet.
class PgIndexBackfillShadowVerificationPaginated : public PgIndexBackfillShadowVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillShadowVerification::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--index_backfill_shadow_verification_dockey_groups_per_rpc=1");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillShadowVerificationPaginated, ::testing::Bool());

// Failover mid-phase: the durable verification state (persisted window, clean-tablet set) is
// what makes resume-with-the-same-window possible; this pins it end to end.
class PgIndexBackfillShadowVerificationFailover : public PgIndexBackfillShadowVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillShadowVerification::UpdateMiniClusterOptions(options);
    options->num_masters = 3;
  }

  int GetNumMasters() const override { return 3; }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillShadowVerificationFailover, ::testing::Bool());

TEST_P(PgIndexBackfillShadowVerificationFailover, ResumesWithPersistedWindowAcrossFailover) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));

  // Hold the verification RPCs open (retryable rejection) so the phase is durably
  // IN_PROGRESS when the master leader steps down.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_verify_unique_index_tablet_rpc", "true"));
  {
    // Scoped: a daemon holds one log listener, and the resume waiter below must be attached
    // BEFORE the stepdown -- the new leader resumes within seconds of election.
    auto start_waiter = cluster_->GetMasterLogWaiter("Starting shadow verification");
    thread_holder_.AddThreadFunctor([this] {
      auto create_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(create_conn.ExecuteFormat(
          "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
    });
    ASSERT_OK(start_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  }

  // The new leader resumes the persisted job: same window, previously clean tablets skipped.
  auto resume_waiter = cluster_->GetMasterLogWaiter("Resuming shadow verification");
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_verify_unique_index_tablet_rpc", "false"));
  ASSERT_OK(resume_waiter.WaitFor(MonoDelta::FromSeconds(120) * kTimeMultiplier));

  thread_holder_.JoinAll();
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Re-activation after failover moves the generation's base_op_index above every marked write
// the first leader produced. The verifier classifies marked records by write-ID domain, not by
// base, so those candidates must still count: a duplicate written entirely before the failover
// is still reported after it.
TEST_P(PgIndexBackfillShadowVerificationFailover, DuplicateWrittenBeforeFailoverIsStillReported) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 7)", kTableName));  // dup b = 7.

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_verify_unique_index_tablet_rpc", "true"));
  {
    auto start_waiter = cluster_->GetMasterLogWaiter("Starting shadow verification");
    thread_holder_.AddThreadFunctor([this] {
      auto create_conn = ASSERT_RESULT(Connect());
      // Observational mode: the build publishes regardless; the outcome is what is pinned.
      ASSERT_OK(create_conn.ExecuteFormat(
          "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
    });
    ASSERT_OK(start_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  }

  // All marked writes exist; the new leader re-activates (base moves up) and resumes the scan.
  auto violation_waiter = cluster_->GetMasterLogWaiter("NOT CLEAN: VERIFY_VIOLATION");
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_verify_unique_index_tablet_rpc", "false"));
  ASSERT_OK(violation_waiter.WaitFor(MonoDelta::FromSeconds(120) * kTimeMultiplier));
  thread_holder_.JoinAll();
}

// Fail-closed verification: the outcome decides publication. CLEAN publishes; anything else
// fails CREATE INDEX through the existing backfill failure path -- the index is never
// READ_WRITE_AND_DELETE and never indisvalid.
class PgIndexBackfillFailClosedVerification : public PgIndexBackfillSkipAllRaftOrdering {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSkipAllRaftOrdering::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--ysql_index_backfill_fail_closed_verification=true");
    // Base-table retention (see the verifier fixture comment; #32565).
    options->extra_tserver_flags.push_back("--timestamp_history_retention_interval_sec=900");
  }

 protected:
  Result<bool> IndexIsValid() {
    return conn_->FetchRow<bool>(Format(
        "SELECT indisvalid FROM pg_index WHERE indexrelid = '$0'::regclass", kIndexName));
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillFailClosedVerification, ::testing::Bool());

TEST_P(PgIndexBackfillFailClosedVerification, CleanBuildPublishes) {
  auto clean_waiter = cluster_->GetMasterLogWaiter(": VERIFY_CLEAN");
  constexpr auto kNumRows = 200;
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (a int, b int, PRIMARY KEY (a ASC)) $1", kTableName,
      GenerateSplitClause(kNumRows, /* num_tablets= */ 4)));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  ASSERT_OK(clean_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
  ASSERT_TRUE(ASSERT_RESULT(IndexIsValid()));
}

TEST_P(PgIndexBackfillFailClosedVerification, ViolationFailsCreateIndex) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 20) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 5)", kTableName));  // dup b = 5.

  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "verification");
  // Same SQLSTATE as a CHECK_ALL duplicate (and vanilla PostgreSQL): the verified violation is
  // a statement about the data, not an infrastructure failure.
  ASSERT_EQ(PgsqlError::ValueFromStatus(status), YBPgErrorCode::YB_PG_UNIQUE_VIOLATION) << status;
  // The keyed violation fingerprint rides the reason into the CREATE INDEX error: a
  // correlatable, non-reversible token in place of the (never-exposed) duplicate value.
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "fingerprint=");

  // Never published: the index exists but is invalid; the base table is unaffected and the
  // invalid index is droppable.
  ASSERT_FALSE(ASSERT_RESULT(IndexIsValid()));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (200, 200)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
}

// An unresolvable INCONCLUSIVE outcome must fail the build the same way: fail-closed means
// "not proven clean", not "proven violated".
class PgIndexBackfillFailClosedInconclusive : public PgIndexBackfillFailClosedVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillFailClosedVerification::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--TEST_force_verify_unique_index_inconclusive=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillFailClosedInconclusive, ::testing::Bool());

TEST_P(PgIndexBackfillFailClosedInconclusive, InconclusiveFailsCreateIndex) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 20) g", kTableName));

  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "verification");
  // Not proven violated, so no unique_violation SQLSTATE is attached.
  ASSERT_NE(PgsqlError::ValueFromStatus(status), YBPgErrorCode::YB_PG_UNIQUE_VIOLATION) << status;
  ASSERT_FALSE(ASSERT_RESULT(IndexIsValid()));
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
}

// A coordinator failure (not a per-tablet outcome) must equally fail the build in gating
// mode: unique indexes the phase never selected are unverified and may not publish.
class PgIndexBackfillFailClosedPhaseFailure : public PgIndexBackfillFailClosedVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillFailClosedVerification::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_fail_unique_index_verification_resolution=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillFailClosedPhaseFailure, ::testing::Bool());

TEST_P(PgIndexBackfillFailClosedPhaseFailure, CoordinatorFailureFailsCreateIndex) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 20) g", kTableName));

  // The data is clean: only the injected coordinator failure can produce INCONCLUSIVE here,
  // and the "coordinator error" reason is produced only by the phase-failure path (never a
  // tablet outcome).
  const auto status = conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(
      status.message().ToBuffer(), "did not pass: VERIFY_INCONCLUSIVE (coordinator error)");
  // No SQLSTATE 23505 for an infrastructure failure (only a verified duplicate carries it).
  ASSERT_STR_NOT_CONTAINS(status.message().ToBuffer(), "duplicate key");

  ASSERT_FALSE(ASSERT_RESULT(IndexIsValid()));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (200, 200)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
}

TEST_P(PgIndexBackfillShadowVerificationPaginated, CleanAcrossManyRpcs) {
  auto clean_waiter = cluster_->GetMasterLogWaiter(": VERIFY_CLEAN");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  ASSERT_OK(clean_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Deadline-driven pagination: shrink the verify RPC budget and slow each group so a clean
// build must complete through several deadline-bounded pages. Regression for the v1 defect
// where a deadline-bounded page's response was serialized exactly at the coordinator's RPC
// deadline -- always discarded, every retry rescanned the same page from its original start
// key, and the retry budget failed the tablet INCONCLUSIVE deterministically.
class PgIndexBackfillShadowVerificationDeadlinePaginated
    : public PgIndexBackfillShadowVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillShadowVerification::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--index_backfill_verify_rpc_timeout_ms=3000");
    options->extra_tserver_flags.push_back(
        "--unique_index_verify_deadline_grace_margin_ms=1000");
    options->extra_tserver_flags.push_back(
        "--TEST_unique_index_verify_delay_per_group_ms=300");
  }
};

INSTANTIATE_TEST_CASE_P(
    , PgIndexBackfillShadowVerificationDeadlinePaginated, ::testing::Bool());

TEST_P(PgIndexBackfillShadowVerificationDeadlinePaginated, CleanAcrossDeadlinePages) {
  auto clean_waiter = cluster_->GetMasterLogWaiter(": VERIFY_CLEAN");

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  // 40 groups x 300ms delay is ~12s of scan against 2s effective pages (3s budget minus the
  // 1s margin): several deadline pages, each returning its resume key inside the margin.
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 40) g", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));

  ASSERT_OK(clean_waiter.WaitFor(MonoDelta::FromSeconds(120) * kTimeMultiplier));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Splitting of the index is fenced from the start of verification until the generation is
// released: the scan runs over a tablet set resolved once after draining in-flight splits. The
// fence reads the job's persisted verification state (IN_PROGRESS or terminal), so it holds
// across master failover; before verification starts (during the build) the same split is
// allowed, and after the funnel releases the generation it is allowed again.
class PgIndexBackfillShadowVerificationSlow : public PgIndexBackfillShadowVerification {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillShadowVerification::UpdateMiniClusterOptions(options);
    // 40 groups x 300ms: a ~12s verification window to split into.
    options->extra_tserver_flags.push_back(
        "--TEST_unique_index_verify_delay_per_group_ms=300");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillShadowVerificationSlow, ::testing::Bool());

TEST_P(PgIndexBackfillShadowVerificationSlow, SplitFencedDuringVerification) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 40) g", kTableName));

  // One log listener per daemon: scope the waiters so they never overlap.
  {
    auto start_waiter = cluster_->GetMasterLogWaiter("Starting shadow verification for");
    thread_holder_.AddThreadFunctor([this] {
      auto create_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(create_conn.ExecuteFormat(
          "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
    });
    ASSERT_OK(start_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  }
  auto release_waiter =
      cluster_->GetMasterLogWaiter("Ordering generation released on all index tablets");

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto index_table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseName, kIndexName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(client->GetTabletsFromTableId(index_table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  const auto index_tablet_id = tablets.Get(0).tablet_id();

  // Verification is scanning: the durable fence refuses the split. Assert the Status text
  // through the master RPC (the skip log line is rate-limited).
  {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>();
    master::SplitTabletRequestPB req;
    req.set_tablet_id(index_tablet_id);
    master::SplitTabletResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
    ASSERT_OK(proxy.SplitTablet(req, &resp, &rpc));
    ASSERT_TRUE(resp.has_error());
    ASSERT_STR_CONTAINS(
        StatusFromPB(resp.error().status()).ToString(),
        "Unique-index verification in progress; splitting is fenced");
  }

  thread_holder_.JoinAll();
  ASSERT_OK(CheckIndexConsistency(kIndexName));
  ASSERT_OK(release_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));

  // Released and the job cleared: the same split is accepted. The split needs SST data.
  ASSERT_OK(cluster_->CallYbAdmin(
      {"flush_table", Format("ysql.$0", kDatabaseName), kIndexName, "30"}));
  ASSERT_OK(cluster_->CallYbAdmin({"split_tablet", index_tablet_id}));
}

class PgIndexBackfillBlockIndisready : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_yb_test_block_index_phase=indisready");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillBlockIndisready, ::testing::Bool());

class PgIndexBackfillBlockIndisreadyAndDoBackfill : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_yb_test_block_index_phase=indisready");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillBlockIndisreadyAndDoBackfill, ::testing::Bool());

// Override the index backfill test to have delays for testing snapshot too old.
class PgIndexBackfillSnapshotTooOld : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_yb_index_state_flags_update_delay=0");
    options->extra_tserver_flags.push_back(Format(
        "--timestamp_history_retention_interval_sec=$0", kHistoryRetentionInterval.ToSeconds()));
  }

 protected:
  const MonoDelta kHistoryRetentionInterval = 3s;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSnapshotTooOld, ::testing::Bool());

// Make sure that, with the backfill_index_check_snapshot_too_old guard disabled, index backfill
// doesn't care about snapshot too old.  Force a situation where the indexed table scan for
// backfill would occur after the committed history cutoff.  A compaction is needed to update this
// committed history cutoff, and the retention period needs to be low enough so that the cutoff is
// ahead of backfill's safe read time.  See issue #6333.  This lenient behavior is only safe when
// the indexed column is not updated after the backfill read time (see issue #32522 and the
// BelowHistoryCutoffReadFailsLoud test below).  The flag pins the legacy escape hatch.
TEST_P(PgIndexBackfillSnapshotTooOld, SnapshotTooOldLegacy) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  constexpr int kTimeoutSec = 3;

  // Disable the guard added for issue #32560 to exercise the legacy lenient behavior.
  ASSERT_OK(cluster_->SetFlagOnTServers("backfill_index_check_snapshot_too_old", "false"));

  // (Make it one tablet for simplicity.)
  LOG(INFO) << "Create table...";
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (c char) SPLIT INTO 1 TABLETS", kTableName));

  LOG(INFO) << "Get table id for indexed table...";
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kDatabaseName, kTableName));

  // Insert something so that reading it would trigger snapshot too old.
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES ('s')", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    LOG(INFO) << "Create index...";
    Status s = conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (c)", kIndexName, kTableName);
    if (!s.ok()) {
      // We are doomed to fail the test.  Before that, let's see if it turns out to be "snapshot too
      // old" or some other unexpected error.
      ASSERT_TRUE(s.IsNetworkError()) << "got unexpected error: " << s;
      ASSERT_TRUE(s.message().ToBuffer().find("Snapshot too old") != std::string::npos)
          << "got unexpected error: " << s;
      // It is "snapshot too old".  Fail now.
      FAIL() << "got snapshot too old: " << s;
    }
  });
  thread_holder_.AddThreadFunctor([this, &client, &table_id] {
    LOG(INFO) << "Begin compact thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Sleep past history retention...";
    SleepFor(kHistoryRetentionInterval);

    LOG(INFO) << "Flush and compact indexed table...";
    ASSERT_OK(client->FlushTables({table_id}, MonoDelta::FromSeconds(kTimeoutSec)));
    ASSERT_OK(client->CompactTables({table_id}, MonoDelta::FromSeconds(kTimeoutSec)));

    LOG(INFO) << "Unblock backfill...";
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();
}

// Verify that compacting the INDEX TABLE after the history retention interval does NOT cause
// backfill writes to fail with "Snapshot too old".  Although the index tablet's history cutoff
// advances past the backfill safe time, the index table has retain_delete_markers=true during
// backfill, so RegisterReaderTimestamp skips the SnapshotTooOld check and allows the read to
// proceed (see the comment there for why retaining delete markers makes that safe).
//
// A UNIQUE index is used because unique index backfill uses PGSQL_INSERT (which requires a read
// snapshot for duplicate checking via ScopedReadOperation::Create), whereas non-unique uses
// PGSQL_UPSERT (which skips the read snapshot entirely).
TEST_P(PgIndexBackfillSnapshotTooOld, SnapshotTooOldOnIndexWritePath) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  constexpr int kTimeoutSec = 3;

  LOG(INFO) << "Create table...";
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int PRIMARY KEY, j int) SPLIT INTO 1 TABLETS", kTableName));

  // Insert a row so backfill has something to write to the index.
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    Status s = conn_->ExecuteFormat("CREATE UNIQUE INDEX $0 ON $1 (j ASC)", kIndexName, kTableName);
    // The backfill write should succeed despite the index tablet's history cutoff having advanced
    // past the backfill safe time, because retain_delete_markers=true during backfill causes
    // RegisterReaderTimestamp to skip the SnapshotTooOld check.
    LOG(INFO) << "CREATE INDEX status: " << s;
    ASSERT_OK(s);
  });
  thread_holder_.AddThreadFunctor([this, &client] {
    LOG(INFO) << "Begin compact thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // Look up the index table id so we can compact it specifically.
    LOG(INFO) << "Get index table id...";
    const std::string index_table_id = ASSERT_RESULT(GetTableIdByTableName(
        client.get(), kDatabaseName, kIndexName));
    LOG(INFO) << "Index table id: " << index_table_id;

    // Write additional rows to the base table while the index is at indisready.  These writes
    // go through the online write path, populating the index table with SST data.  Without this,
    // the index table is empty and flush/compact would not advance the history cutoff.
    LOG(INFO) << "Insert rows to generate index SST data...";
    PGConn write_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    for (int i = 2; i <= 10; i++) {
      ASSERT_OK(write_conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, $2)", kTableName, i, i * 10));
    }

    LOG(INFO) << "Sleep past history retention...";
    SleepFor(kHistoryRetentionInterval);

    // Flush and compact the INDEX table (not the base table) to advance the index tablet's
    // history cutoff past the backfill safe time.
    LOG(INFO) << "Flush and compact index table...";
    ASSERT_OK(client->FlushTables({index_table_id}, MonoDelta::FromSeconds(kTimeoutSec)));
    ASSERT_OK(client->CompactTables({index_table_id}, MonoDelta::FromSeconds(kTimeoutSec)));

    LOG(INFO) << "Unblock backfill...";
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();
}

// Override the snapshot-too-old test to turn off packed rows.  With packed rows on, a full
// compaction repacks each row, folding the row's current column values forward, which masks the
// below-cutoff read (see issue #32522 trigger conditions).  With packed rows off, the compaction
// does per-column overwrite garbage collection and drops the as-of-read-time version of an updated
// column, so a backfill read below the history cutoff reconstructs a wrong (NULL) value.
class PgIndexBackfillSnapshotTooOldPackedRowsOff : public PgIndexBackfillSnapshotTooOld {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillSnapshotTooOld::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_enable_packed_row=false");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillSnapshotTooOldPackedRowsOff, ::testing::Bool());

// Regression test for issue #32522 / #32560: a backfill base-table read below the base table's
// history cutoff must fail loud with "Snapshot too old" instead of silently building a wrong index.
// This is the scenario of the SnapshotTooOldLegacy test above plus the one missing ingredient: an
// UPDATE of the indexed column after the backfill read time is chosen.  Once history retention
// expires and the base table is compacted, the as-of-read-time value of the indexed column is
// garbage-collected, so a read at the backfill read time can no longer produce a correct result.
// 1. Backfill blocks after choosing its read time (TEST_block_do_backfill).
// 2. UPDATE moves the indexed column j: 10 -> 20.  Index maintenance (index is at indisready)
//    writes the j=20 index entry and deletes the j=10 entry at a hybrid time above the backfill
//    read time.
// 3. History retention expires, and a flush + compact garbage-collects the j=10 version from the
//    base table (packed rows are off, so the compaction does not fold the current value forward).
// 4. Backfill unblocks and scans the base table at its read time, which is now below the committed
//    history cutoff.  It must fail with "Snapshot too old".  Without the guard, it reads j as NULL
//    and writes a (NULL, i=1) index entry that index maintenance never wrote-then-deleted, leaving
//    a permanent inconsistency that yb_index_check reports.
// Also verify the loud failure leaves a retryable state: drop the invalid index, re-run CREATE
// INDEX, and check consistency.
//
// TODO(#32565): once base-table history is pinned at the backfill read time, this scenario builds a
// consistent index and CREATE INDEX succeeds.  Rework this test to disable the pinning so the
// below-cutoff guard keeps regression coverage.
TEST_P(PgIndexBackfillSnapshotTooOldPackedRowsOff, BelowHistoryCutoffReadFailsLoud) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  constexpr int kTimeoutSec = 3;
  std::atomic<int64_t> unblock_time_micros{0};

  LOG(INFO) << "Create table...";
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int PRIMARY KEY, j int) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kTableName));

  LOG(INFO) << "Get table id for indexed table...";
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kDatabaseName, kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this, &unblock_time_micros] {
    LOG(INFO) << "Begin create thread";
    Status s = conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (j)", kIndexName, kTableName);
    LOG(INFO) << "CREATE INDEX status: " << s;
    if (s.ok()) {
      // The old, silent-corruption behavior of issue #32522: backfill read the base table below the
      // history cutoff and built the index from garbage-collected state.  Surface the resulting
      // inconsistency in the test failure output.
      Status index_check_status = CheckIndexConsistency(kIndexName);
      FAIL() << "CREATE INDEX unexpectedly succeeded (expected \"Snapshot too old\"). "
             << "yb_index_check: " << index_check_status;
    }
    ASSERT_TRUE(s.IsNetworkError()) << "got unexpected error: " << s;
    ASSERT_TRUE(s.message().ToBuffer().find("Snapshot too old") != std::string::npos)
        << "got unexpected error: " << s;
    // The failure should come from the first rejected backfill chunk, not from exhausting
    // index_backfill_rpc_max_retries (150 retries with up to 10 min delay each).
    const auto unblocked_at = unblock_time_micros.load();
    ASSERT_NE(unblocked_at, 0);
    const auto elapsed = MonoDelta::FromMicroseconds(
        MonoTime::Now().GetDeltaSinceMin().ToMicroseconds() - unblocked_at);
    LOG(INFO) << "CREATE INDEX failed " << elapsed << " after backfill was unblocked";
    const MonoDelta max_failure_delay = RegularBuildVsSanitizers(60s, 120s);
    ASSERT_LT(elapsed, max_failure_delay);
  });
  thread_holder_.AddThreadFunctor([this, &client, &table_id, &unblock_time_micros] {
    LOG(INFO) << "Begin compact thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // Update the indexed column after the backfill read time was chosen.  This is what makes a read
    // below the history cutoff produce a wrong index rather than a benign stale-but-equal read.
    LOG(INFO) << "Update indexed column...";
    PGConn update_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(update_conn.ExecuteFormat("UPDATE $0 SET j = 20 WHERE i = 1", kTableName));

    LOG(INFO) << "Sleep past history retention...";
    SleepFor(kHistoryRetentionInterval);

    LOG(INFO) << "Flush and compact indexed table...";
    ASSERT_OK(client->FlushTables({table_id}, MonoDelta::FromSeconds(kTimeoutSec)));
    ASSERT_OK(client->CompactTables({table_id}, MonoDelta::FromSeconds(kTimeoutSec)));

    LOG(INFO) << "Unblock backfill...";
    unblock_time_micros.store(MonoTime::Now().GetDeltaSinceMin().ToMicroseconds());
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();

  // The rejection must also be counted by the backfill_reads_rejected_below_history_cutoff metric.
  ASSERT_GE(ASSERT_RESULT(TotalBackfillReadsRejectedBelowHistoryCutoff(cluster_.get())), 1);

  // The failed CREATE INDEX leaves an invalid index.  Verify the documented recovery path works:
  // drop it and retry (backfill is no longer blocked, so the retry chooses a fresh read time and
  // succeeds).
  LOG(INFO) << "Drop invalid index and retry...";
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX IF EXISTS $0", kIndexName));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (j)", kIndexName, kTableName));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Make sure that read time (and write time) for backfill works.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ---------------------------------
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill
//     - get safe time for read
//                                                UPDATE a few rows of the indexed table
//     - do the actual backfill
//   - indisvalid
// The backfill should use the values before update when writing to the index.  The updates should
// write and delete to the index because of permissions.  Since backfill writes with an ancient
// timestamp, the updates should appear to have happened after the backfill.
TEST_P(PgIndexBackfillBlockDoBackfill, ReadTime) {
  constexpr auto kNumRows = 100;
  constexpr auto kDeltaInCols = 10;
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int, j int, PRIMARY KEY (i ASC))", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g + $1 FROM generate_series(1, $2) g",
      kTableName, kDeltaInCols, kNumRows));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    constexpr auto kNumSplits = 10;
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 (j ASC) $2", kIndexName, kTableName,
        GenerateSplitClause(kNumRows, kNumSplits)));
    LOG(INFO) << "Done create thread";
  });
  std::set<int> updated_keys;
  constexpr auto kNewDeltaInCols = 200;
  thread_holder_.AddThreadFunctor([this, &updated_keys, kNewDeltaInCols] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Updating rows";
    while (updated_keys.size() < 10) {
      unsigned int seed = SeedRandom();
      updated_keys.insert((rand_r(&seed) % kNumRows) + 1);
    }
    for (auto key : updated_keys) {
      ASSERT_OK(conn_->ExecuteFormat(
        "UPDATE $0 SET j = i + $1 WHERE i = $2", kTableName, kNewDeltaInCols, key));
    }
    LOG(INFO) << "Updated rows: " << AsString(updated_keys);

    // It should still be in the backfill stage.
    ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(
        kIndexName, IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady})));

    LOG(INFO) << "resume backfill";
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();

  // Index scan to verify contents of index table.
  for (int key : updated_keys) {
    std::string query = Format("SELECT * FROM $0 WHERE j = $1", kTableName, key + kNewDeltaInCols);
    ASSERT_OK(WaitForIndexScan(query));
    const auto row = ASSERT_RESULT((conn_->FetchRow<int32_t, int32_t>(query)));
    // Make sure that the update is visible.
    ASSERT_EQ(row, (decltype(row){key, key + kNewDeltaInCols}));
  }

  // Make sure that the updated index keys have indeed been deleted.
  for (int key : updated_keys) {
    std::string query = Format("SELECT * FROM $0 WHERE j = $1", kTableName, key + kDeltaInCols);
    ASSERT_OK(WaitForIndexScan(query));
    const auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, int32_t>(query)));
    ASSERT_EQ(rows.size(), 0);
  }
}

// Make sure that updates at each stage of multi-stage CREATE INDEX work.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ---------------------------------
//   CREATE INDEX
//   - indislive
//                                                UPDATE a row of the indexed table
//   - indisready
//                                                UPDATE a row of the indexed table
//   - indisvalid
//                                                UPDATE a row of the indexed table
// Updates should succeed and get written to the index.
TEST_P(PgIndexBackfillBlockIndisready, YB_DISABLE_TEST_IN_TSAN(Permissions)) {
  const CoarseDuration kThreadWaitTime = 60s;
  const std::array<std::tuple<IndexStateFlags, int, std::string>, 3> infos = {
    std::make_tuple(IndexStateFlags{IndexStateFlag::kIndIsLive}, 2, "postbackfill"),
    std::make_tuple(
        IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady}, 3, "none"),
    std::make_tuple(
        IndexStateFlags{
          IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady, IndexStateFlag::kIndIsValid},
        4,
        "none"),
  };
  std::atomic<int> updates(0);

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int, j int, PRIMARY KEY (i ASC))", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(0, 5), generate_series(10, 15))", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (j ASC)", kIndexName, kTableName));
  });
  thread_holder_.AddThreadFunctor([this, &infos, &updates] {
    LOG(INFO) << "Begin write thread";
    for (const auto& tup : infos) {
      const IndexStateFlags& index_state_flags = std::get<0>(tup);
      int key = std::get<1>(tup);
      const auto& label = std::get<2>(tup);

      ASSERT_OK(WaitForIndexStateFlags(index_state_flags));
      LOG(INFO) << "running UPDATE on i = " << key;
      ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = j + 100 WHERE i = $1", kTableName, key));
      LOG(INFO) << "done running UPDATE on i = " << key;

      // Unblock state change (if any).
      ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(kIndexName, index_state_flags)));
      ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", label));
      updates++;
    }
  });
  thread_holder_.WaitAndStop(kThreadWaitTime);

  ASSERT_EQ(updates.load(std::memory_order_acquire), infos.size());

  for (const auto& tup : infos) {
    int key = std::get<1>(tup);

    // Verify contents of index table.
    LOG(INFO) << "verifying i = " << key;
    const std::string query = Format(
        "WITH j_idx AS (SELECT * FROM $0 ORDER BY j) SELECT j FROM j_idx WHERE i = $1",
        kTableName,
        key);
    ASSERT_OK(WaitForIndexScan(query));
    // Make sure that the update is visible.
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(query)), key + 110);
  }
}

// Make sure that writes during CREATE UNIQUE INDEX don't cause unique duplicate row errors to be
// thrown.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ---------------------------------
//                                                INSERT row(s) to the indexed table
//   CREATE UNIQUE INDEX
//                                                INSERT row(s) to the indexed table
//   - indislive
//                                                INSERT row(s) to the indexed table
//   - indisready
//                                                INSERT row(s) to the indexed table
//   - backfill
//                                                INSERT row(s) to the indexed table
//   - indisvalid
//                                                INSERT row(s) to the indexed table
// Particularly pay attention to the insert between indisready and backfill.  The insert
// should cause a write to go to the index.  Backfill should choose a read time after this write, so
// it should try to backfill this same row.  Rather than conflicting when we see the row already
// exists in the index during backfill, check whether the rows match, and don't error if they do.
TEST_P(PgIndexBackfillSlow, CreateUniqueIndexWithOnlineWrites) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));

  std::vector<std::string> allowed_msgs = kIndexDdlConcurrentDmlAllowedMsgs;
  // TODO(#33037): drop this when CREATE INDEX stops bumping the indexed table's schema version.
  allowed_msgs.emplace_back("schema version mismatch");
  // Start a thread that continuously inserts distinct values.  The hope is that this would cause
  // inserts to happen at all permissions.
  thread_holder_.AddThreadFunctor([this, allowed_msgs, &stop = thread_holder_.stop_flag()] {
    LOG(INFO) << "Begin write thread";
    PGConn insert_conn = ASSERT_RESULT(Connect());
    int i = 0;
    while (!stop.load(std::memory_order_acquire)) {
      Status status = insert_conn.ExecuteFormat("INSERT INTO $0 VALUES ($1)", kTableName, ++i);
      if (!status.ok()) {
        // Ignore transient errors that likely occur when changing index permissions.
        ASSERT_TRUE(status.IsNetworkError()) << status;
        const std::string msg = status.message().ToBuffer();
        ASSERT_TRUE(MessageAllowed(msg, allowed_msgs)) << status;
        LOG(WARNING) << "ignoring transient error: " << status.message().ToBuffer();
      }
    }
  });

  // Create unique index (should not complain about duplicate row).
  LOG(INFO) << "Create unique index...";
  ASSERT_OK(conn_->ExecuteFormat("CREATE UNIQUE INDEX ON $0 (i ASC)", kTableName));

  thread_holder_.Stop();
}

// Simulate the following:
//   Session A                                    Session B
//   ------------------------------------         -------------------------------------------
//   CREATE TABLE (i, j, PRIMARY KEY (i))
//                                                INSERT (1, 'a')
//   CREATE UNIQUE INDEX (j)
//   - DELETE_ONLY perm
//                                                DELETE (1, 'a')
//                                                (delete (1, 'a') to index)
//                                                INSERT (2, 'a')
//   - WRITE_DELETE perm
//   - BACKFILL perm
//     - get safe time for read
//                                                INSERT (3, 'a')
//                                                (insert (3, 'a') to index)
//     - do the actual backfill
//                                                (insert (2, 'a') to index--detect conflict)
//   - READ_WRITE_DELETE perm
// This test is for issue #6208.
TEST_P(PgIndexBackfillBlockIndisreadyAndDoBackfill, CreateUniqueIndexWriteAfterSafeTime) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j char, PRIMARY KEY (i))", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 'a')", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    LOG(INFO) << "Creating index...";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    Status s = create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (j ASC)", kIndexName, kTableName);
    ASSERT_NOK(s);
    ASSERT_TRUE(s.IsNetworkError());
    ASSERT_TRUE(s.message().ToBuffer().find("duplicate key value") != std::string::npos) << s;
  });
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin write thread";
    {
      const IndexStateFlags index_state_flags{IndexStateFlag::kIndIsLive};

      LOG(INFO) << "Wait for indislive index state flag";
      ASSERT_OK(WaitForIndexStateFlags(index_state_flags));

      LOG(INFO) << "Do delete and insert";
      ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE i = 1", kTableName));
      ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (2, 'a')", kTableName));

      LOG(INFO) << "Check we're not yet at indisready index state flag";
      ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(kIndexName, index_state_flags)));
    }

    // Unblock CREATE INDEX waiting to set indisready.  The next blocking point is by master's
    // TEST_block_do_backfill.
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));

    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Do insert between safe time and backfill";
    ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (3, 'a')", kTableName));

    // Unblock CREATE INDEX waiting to do backfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();

  // Check.
  {
    CoarseBackoffWaiter waiter(CoarseMonoClock::Now() + 10s, CoarseMonoClock::Duration::max());
    while (true) {
      auto result = conn_->FetchRow<PGUint64>(Format("SELECT count(*) FROM $0", kTableName));
      if (result.ok()) {
        ASSERT_EQ(*result, 2);
        break;
      }
      auto& s = result.status();
      ASSERT_TRUE(s.IsNetworkError()) << s;
      ASSERT_TRUE(s.message().ToBuffer().find("schema version mismatch") != std::string::npos) << s;
      ASSERT_TRUE(waiter.Wait());
    }
  }
}

// Simulate the following:
//   Session A                                    Session B
//   ------------------------------------         -------------------------------------------
//   CREATE TABLE (i, j, PRIMARY KEY (i))
//                                                INSERT (1, 'a')
//   CREATE UNIQUE INDEX (j)
//   - indislive
//   - indisready
//   - backfill stage
//     - get safe time for read
//                                                DELETE (1, 'a')
//                                                (delete (1, 'a') to index)
//     - do the actual backfill
//       (insert (1, 'a') to index)
//   - indisvalid
// This test is for issue #6811.  Remember, backfilled rows get written with write time = safe time,
// so they should have an MVCC timestamp lower than that of the deletion.  If deletes to the index
// aren't written, then this test will always fail because the backfilled row has no delete to cover
// it.  If deletes to the index aren't retained, then this test will fail if compactions get rid of
// the delete before the backfilled row gets written.
TEST_P(PgIndexBackfillBlockDoBackfill, RetainDeletes) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, j char, PRIMARY KEY (i))", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 'a')", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    LOG(INFO) << "Creating index";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (j ASC)", kIndexName, kTableName));
  });
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Deleting row";
    ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE i = 1", kTableName));

    // It should still be in the backfill stage.
    ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(
        kIndexName, IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady})));

    // Unblock CREATE INDEX waiting to do backfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();

  // Check.
  auto result = conn_->FetchRow<PGUint64>(Format(
      "SELECT count(*) FROM $0 WHERE j = 'a'", kTableName));
  if (result.ok()) {
    ASSERT_EQ(*result, 0);
  } else {
    auto& s = result.status();
    ASSERT_TRUE(s.IsNetworkError()) << "unexpected status: " << s;
    const std::string msg = s.message().ToBuffer();
    if (msg.find("Given ybctid is not associated with any row in table") == std::string::npos) {
      FAIL() << "unexpected status: " << s;
    }
    FAIL() << "delete to index was not present by the time backfill happened: " << s;
  }
}

TEST_P(PgIndexBackfillBlockDoBackfill, IndexScanVisibility) {
  ExternalTabletServer* diff_ts = cluster_->tablet_server(1);
  // Make sure default tserver is 0.  At the time of writing, this is set in
  // PgWrapperTestBase::SetUp.
  ASSERT_NE(pg_ts, diff_ts);

  LOG(INFO) << "Create connection to run CREATE INDEX";
  PGConn create_index_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  LOG(INFO) << "Create connection to the same tablet server as the one running CREATE INDEX";
  PGConn same_ts_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  LOG(INFO) << "Create connection to a different tablet server from the one running CREATE INDEX";
  PGConn diff_ts_conn = ASSERT_RESULT(PGConnBuilder({
    .host = diff_ts->bind_host(),
    .port = diff_ts->ysql_port(),
    .dbname = kDatabaseName
  }).Connect());

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));

  thread_holder_.AddThreadFunctor([this, &same_ts_conn, &diff_ts_conn] {
    LOG(INFO) << "Begin select thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Load DocDB table/index schemas to pggate cache for the other connections";
    ASSERT_RESULT(same_ts_conn.FetchFormat("SELECT * FROM $0 WHERE i = 2", kTableName));
    ASSERT_RESULT(diff_ts_conn.FetchFormat("SELECT * FROM $0 WHERE i = 2", kTableName));

    // Unblock DoBackfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });

  LOG(INFO) << "Create index...";
  ASSERT_OK(create_index_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName));
  ASSERT_TRUE(thread_holder_.stop_flag())
      << "select thread did not finish by the time CREATE INDEX ended";
  CoarseTimePoint start_time = CoarseMonoClock::Now();

  LOG(INFO) << "Check for index scan...";
  const std::string query = Format("SELECT * FROM $0 WHERE i = 2", kTableName);
  // The session that ran CREATE INDEX should immediately be ready for index scan.
  ASSERT_TRUE(ASSERT_RESULT(create_index_conn.HasIndexScan(query)));
  // Eventually, the other sessions should see the index as public.  They may take some time because
  // they don't know about the latest catalog update until
  // 1. master sends catalog version through heartbeat to tserver
  // 2. tserver shares catalog version to postgres through shared memory
  // Another avenue to learn that the index is public is to send a request to tserver and get a
  // schema version mismatch on the indexed table.  Since HasIndexScan uses EXPLAIN, it doesn't hit
  // tserver, so postgres will be unaware until catalog version is updated in shared memory.  Expect
  // 0s-1s since default heartbeat period is 1s (see flag heartbeat_interval_ms).
  ASSERT_OK(WaitFor(
      [&query, &same_ts_conn, &diff_ts_conn]() -> Result<bool> {
        bool same_ts_has_index_scan = VERIFY_RESULT(same_ts_conn.HasIndexScan(query));
        bool diff_ts_has_index_scan = VERIFY_RESULT(diff_ts_conn.HasIndexScan(query));
        LOG(INFO) << "same_ts_has_index_scan: " << same_ts_has_index_scan
                  << ", "
                  << "diff_ts_has_index_scan: " << diff_ts_has_index_scan;
        return same_ts_has_index_scan && diff_ts_has_index_scan;
      },
      30s,
      "Wait for IndexScan"));
  LOG(INFO) << "It took " << yb::ToString(CoarseMonoClock::Now() - start_time)
            << " for other sessions to notice that the index became public";
}

TEST_P(PgIndexBackfillTest, SimulateEmptyIndexesForStackOverflow) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_simulate_empty_indexes_during_backfill", "true"));

  LOG(INFO) << "Create connection to run CREATE INDEX";
  PGConn create_index_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  LOG(INFO) << "Create index...";
  // The failed BackfillChunk/BackfillTable will not update the
  // backfill_error_message in IndexInfoPB for kIndexName. Thus the following
  // CREATE INDEX won't bubble up an error from the backfill job failing.
  ASSERT_OK(create_index_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName));

  cluster_->AssertNoCrashes();
}

// Override to have smaller backfill deadline.
class PgIndexBackfillClientDeadline : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--backfill_index_client_rpc_timeout_ms=3000");
  }
};

// A failed YSQL unique index sits at WRITE_AND_DELETE_WHILE_REMOVING until DROP INDEX removes it,
// and a later CREATE INDEX on the table leaves it there (#28849).  One that a build with the #28849
// regression walked further, to DELETE_ONLY_WHILE_REMOVING or INDEX_UNUSED, is left there too: a
// later CREATE INDEX neither advances nor deletes it, the table keeps working, and DROP INDEX
// removes it (#34162).  TEST_ysql_walk_removing_index_permissions restores the regression's walk so
// the stranded states can be built on fixed code.
TEST_P(PgIndexBackfillTest, StrandedRemovingPermissionIndexIsLeftAlone) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE foo(id int, id2 int)"));
  // Duplicate id values make the unique index below fail its backfill.
  ASSERT_OK(conn.Execute("INSERT INTO foo VALUES (1, 1), (2, 2), (1, 3), (2, 4)"));
  auto status = conn.Execute("CREATE UNIQUE INDEX CONCURRENTLY id_idx ON foo(id)");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "foo"));
  const auto index_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "id_idx"));
  auto index_permission = [&]() -> Result<IndexPermissions> {
    auto info = std::make_shared<client::YBTableInfo>();
    Synchronizer sync;
    RETURN_NOT_OK(client->GetTableSchemaById(table_id, info, sync.AsStatusCallback()));
    RETURN_NOT_OK(sync.Wait());
    return VERIFY_RESULT(info->index_map.FindIndex(index_id))->index_permissions();
  };
  auto docdb_indexes = [&]() -> Result<std::set<std::string>> {
    std::set<std::string> names;
    for (const auto& table : VERIFY_RESULT(client->ListTables())) {
      if (table.namespace_name() == kDatabaseName && table.table_name().starts_with("id_idx")) {
        names.insert(table.table_name());
      }
    }
    return names;
  };
  ASSERT_EQ(ASSERT_RESULT(index_permission()),
            IndexPermissions::INDEX_PERM_WRITE_AND_DELETE_WHILE_REMOVING);

  // Fixed code leaves the failed index where it is.  It still takes writes there, so it still
  // enforces uniqueness on id even though postgres considers it invalid.
  ASSERT_OK(conn.Execute("CREATE UNIQUE INDEX CONCURRENTLY id_idx2 ON foo(id2)"));
  ASSERT_EQ(ASSERT_RESULT(index_permission()),
            IndexPermissions::INDEX_PERM_WRITE_AND_DELETE_WHILE_REMOVING);
  ASSERT_OK(conn.Execute("INSERT INTO foo VALUES (5, 5)"));
  status = conn.Execute("INSERT INTO foo VALUES (5, 6)");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");

  // Walk it one step the way the regression did.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_ysql_walk_removing_index_permissions", "true"));
  ASSERT_OK(conn.Execute("CREATE INDEX CONCURRENTLY id_idx3 ON foo(id2)"));
  ASSERT_EQ(ASSERT_RESULT(index_permission()),
            IndexPermissions::INDEX_PERM_DELETE_ONLY_WHILE_REMOVING);
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_ysql_walk_removing_index_permissions", "false"));

  // Fixed code leaves it there.
  ASSERT_OK(conn.Execute("CREATE INDEX CONCURRENTLY id_idx4 ON foo(id2)"));
  ASSERT_EQ(ASSERT_RESULT(index_permission()),
            IndexPermissions::INDEX_PERM_DELETE_ONLY_WHILE_REMOVING);

  // Walk it to INDEX_UNUSED, the state whose DocDB table the regression deleted.  The master logs
  // the index instead.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_ysql_walk_removing_index_permissions", "true"));
  LogWaiter ignored_waiter(cluster_->GetLeaderMaster(), "Ignoring YSQL index");
  ASSERT_OK(conn.Execute("CREATE INDEX CONCURRENTLY id_idx5 ON foo(id2)"));
  ASSERT_OK(ignored_waiter.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  ASSERT_EQ(ASSERT_RESULT(index_permission()), IndexPermissions::INDEX_PERM_INDEX_UNUSED);
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_ysql_walk_removing_index_permissions", "false"));

  // The table keeps working with the stranded index in place: schema version reports are processed,
  // another index builds, and DML runs.
  ASSERT_OK(conn.Execute("CREATE INDEX CONCURRENTLY id_idx6 ON foo(id2)"));
  ASSERT_EQ(ASSERT_RESULT(index_permission()), IndexPermissions::INDEX_PERM_INDEX_UNUSED);
  ASSERT_TRUE(ASSERT_RESULT(docdb_indexes()).contains("id_idx"));
  ASSERT_OK(conn.Execute("INSERT INTO foo VALUES (6, 6)"));

  // DROP INDEX is how it goes away.
  ASSERT_OK(conn.Execute("DROP INDEX id_idx"));
  ASSERT_FALSE(ASSERT_RESULT(docdb_indexes()).contains("id_idx"));
  ASSERT_OK(conn.Execute("INSERT INTO foo VALUES (7, 7)"));
  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM foo"));
  ASSERT_EQ(count, 7);

  // The healthy indexes drop as usual, from postgres and from DocDB.
  for (int i = 2; i <= 6; ++i) {
    ASSERT_OK(conn.ExecuteFormat("DROP INDEX id_idx$0", i));
  }
  count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_class WHERE relname LIKE 'id_idx%'"));
  ASSERT_EQ(count, 0);
  ASSERT_TRUE(ASSERT_RESULT(docdb_indexes()).empty());
}

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillClientDeadline, ::testing::Bool());

// Make sure that the postgres timeout when waiting for backfill to finish causes the index to not
// become public.  Simulate the following:
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill
//     - get safe time for read
//   - (timeout)
TEST_P(PgIndexBackfillClientDeadline, WaitBackfillTimeout) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  Status status = conn_->ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName);
  ASSERT_TRUE(HasClientTimedOut(status)) << status;

  // Make sure that the index is not public.
  ASSERT_FALSE(ASSERT_RESULT(conn_->HasIndexScan(Format(
      "SELECT * FROM $0 WHERE i = 1",
      kTableName))));
}

// Make sure that you can still drop an index that failed to fully create.
TEST_P(PgIndexBackfillClientDeadline, DropAfterFail) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  Status status = conn_->ExecuteFormat("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName);
  ASSERT_TRUE(HasClientTimedOut(status)) << status;

  // Unblock DoBackfill.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));

  // Make sure that the index exists in DocDB metadata.
  auto tables = ASSERT_RESULT(client->ListTables());
  bool found = false;
  for (const auto& table : tables) {
    if (table.namespace_name() == kDatabaseName && table.table_name() == kIndexName) {
      found = true;
      break;
    }
  }
  ASSERT_TRUE(found);

  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

  // Make sure that the index is gone.
  // Check postgres metadata.
  auto value = ASSERT_RESULT(conn_->FetchRow<PGUint64>(
      Format("SELECT COUNT(*) FROM pg_class WHERE relname = '$0'", kIndexName)));
  ASSERT_EQ(value, 0);
  // Check DocDB metadata.
  tables = ASSERT_RESULT(client->ListTables());
  for (const auto& table : tables) {
    ASSERT_FALSE(table.namespace_name() == kDatabaseName && table.table_name() == kIndexName);
  }
}

class PgIndexBackfillClientDeadlineNoTableLocks : public PgIndexBackfillClientDeadline {};

// With object locking, DROP INDEX waits on the table lock CREATE INDEX holds, so the drop in
// DropBeforeBackfillRequest cannot interleave and the scenario needs
// enable_object_locking_for_table_locks off.
INSTANTIATE_TEST_CASE_P(, PgIndexBackfillClientDeadlineNoTableLocks, ::testing::Values(false));

// A DROP INDEX between the index's creation and its BackfillIndex request removes the index from
// the indexed table's list while the index table is still being deleted.  The request must fail
// fast, not wait out the client deadline polling for a permission that never comes.  Simulate the
// following:
//   Session A                                    Session B
//   --------------------------                   ----------------------
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill (blocked before the request)
//                                                DROP INDEX
//   - BackfillIndex request
TEST_P(PgIndexBackfillClientDeadlineNoTableLocks, DropBeforeBackfillRequest) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  // The drop removes the index from the indexed table's list when its transaction commits and
  // leaves the index table DELETING, where the master still finds it, until every tablet replica
  // reports its deletion.  A request that no longer finds the table fails with NotFound instead of
  // reaching the permission check.  Have every tserver refuse its DeleteTablet RPCs, so the
  // master's delete tasks keep retrying and the table stays DELETING, as it does while a tserver
  // holding a replica is down.  The table then never reaches DELETED, so the post-commit DDL
  // verification wait in DROP INDEX would run to its deadline.  Turn the wait off so the drop
  // returns at commit.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_rpc_delete_tablet_fail", "true"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_ddl_transaction_wait_for_ddl_verification", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  // Runs before the holder joins the create thread, so an assertion that fires while the thread
  // is blocked fails the test instead of hanging it.
  auto unblock = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"), "unblock pg");
  });
  std::vector<ExternalDaemon*> tablet_servers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    tablet_servers.push_back(cluster_->tablet_server(i));
  }
  LogWaiter log_waiter(tablet_servers, "blocking concurrent index backfill");

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    // We don't want the DROP INDEX to face a serialization error when acquiring the FOR UPDATE lock
    // on the catalog version row.
    ASSERT_OK(create_conn.Execute("SET yb_user_ddls_preempt_auto_analyze=false"));
    Status status = create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName);
    ASSERT_NOK(status);
    ASSERT_FALSE(HasClientTimedOut(status)) << status;
    ASSERT_STR_CONTAINS(status.ToString(), "is not an index of");
  });
  ASSERT_OK(log_waiter.WaitFor(60s * kTimeMultiplier));

  LOG(INFO) << "Drop index";
  ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseName, kTableName));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto info = std::make_shared<client::YBTableInfo>();
    Synchronizer sync;
    RETURN_NOT_OK(client->GetTableSchemaById(table_id, info, sync.AsStatusCallback()));
    RETURN_NOT_OK(sync.Wait());
    return info->index_map.empty();
  }, 60s * kTimeMultiplier, "Wait for the index to leave the indexed table"));

  // Unblock CREATE INDEX to send the request.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  thread_holder_.JoinAll();
}

// Override to have a 30s BackfillIndex client timeout.
class PgIndexBackfillFastClientTimeout : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--backfill_index_client_rpc_timeout_ms=30000");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillFastClientTimeout, ::testing::Bool());

// Make sure that DROP INDEX during backfill is handled well.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ----------------------
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill
//     - get safe time for read
//                                                DROP INDEX
TEST_P(PgIndexBackfillFastClientTimeout, DropWhileBackfilling) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  const auto index_creation_query = Format("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName);
  {
    const auto se = ScopeExit([this] {  thread_holder_.JoinAll(); });
    // conn_ should be used by at most one thread for thread safety.
    thread_holder_.AddThreadFunctor([this, &index_creation_query] {
      LOG(INFO) << "Begin create thread";
      auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      // We don't want the DROP INDEX to face a serialization error when acquiring the FOR UPDATE
      // lock on the catalog version row.
      ASSERT_OK(create_conn.Execute("SET yb_user_ddls_preempt_auto_analyze=false"));
      const auto status = create_conn.Execute(index_creation_query);
      ASSERT_TRUE(
          EnableTableLocks() ? HasClientTimedOut(status) : HasIndexNotFound(status)) << status;
    });
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Drop index";
    ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

    // Unblock CREATE INDEX waiting to do backfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  }
  // Tearing the cluster down while the dropped index's backfill is still in flight may take a
  // long time (for example due to #35874). A table has at most one backfill in progress at a
  // time, so successful creation of the same index means the previous one has finished.
  ASSERT_OK(conn_->Execute(index_creation_query));
}

// Override the index backfill test class to have a default client admin timeout one second smaller
// than backfill delay.  Also, ensure client backfill timeout is high, and set num_tablets to 1 to
// make the test finish more quickly.
class PgIndexBackfillFastDefaultClientTimeout : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(Format(
        "--TEST_slowdown_backfill_by_ms=$0",
        kBackfillDelay.ToMilliseconds()));
    options->extra_tserver_flags.push_back(Format(
        "--yb_client_admin_operation_timeout_sec=$0", (kBackfillDelay - 1s).ToSeconds()));
    options->extra_tserver_flags.push_back("--backfill_index_client_rpc_timeout_ms=60000"); // 1m
    options->extra_tserver_flags.push_back("--ysql_num_tablets=1");
  }
 protected:
  const MonoDelta kBackfillDelay = RegularBuildVsSanitizers(7s, 14s);
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillFastDefaultClientTimeout, ::testing::Bool());

// Simply create table and index.  The CREATE INDEX should not timeout during backfill because the
// BackfillIndex request from postgres should use the backfill_index_client_rpc_timeout_ms timeout
// (default 60m) rather than the small yb_client_admin_operation_timeout_sec.
TEST_P(PgIndexBackfillFastDefaultClientTimeout, LowerDefaultClientTimeout) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  // This should not time out.
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName));
}

// Three masters, for failover tests.  The 30 second BackfillIndex client timeout bounds how long
// a failover test can hang inside CREATE INDEX when the backfill fails to resume: the call then
// returns an error and the test fails, instead of waiting out the default 60 minute timeout and
// being killed at the test timeout without an assertion.
class PgIndexBackfillMultiMaster : public PgIndexBackfillFastClientTimeout {
 public:
  int GetNumMasters() const override { return 3; }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillMultiMaster, ::testing::Bool());

// Master leader failover at each block point of an online index build: block CREATE INDEX, fail the
// master leader over, check the build is still blocked at the same point, unblock, and require the
// build to complete with a consistent index.  The block points are in postgres and master.
TEST_P(PgIndexBackfillMultiMaster, MasterFailoverAtEachIndexBuildPhase) {
  constexpr int kNumRows = 10;
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  std::vector<ExternalDaemon*> tablet_servers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    tablet_servers.push_back(cluster_->tablet_server(i));
  }

  enum class Block {
    // ysql_yb_test_block_index_phase, in postgres.
    kPgPhase,
    // TEST_slowdown_alter_table_rpcs_ms on the leader, in the master's BackfillIndex after it
    // persisted DO_BACKFILL and before it responds.  The new leader resumes the backfill after the
    // failover, so TEST_block_do_backfill is set as well and the resumed backfill blocks in the
    // master's DoBackfill like the kMasterBackfill row's does.
    kBackfillRequest,
    // TEST_block_do_backfill, in the master after it has chosen the backfill read time.
    kMasterBackfill,
  };
  enum class Failover { kStepDown, kKill };
  struct Phase {
    std::string name;
    Block block;
    Failover failover;
    std::string log_msg;
    // What other sessions see in pg_index while blocked.  nullopt: the transaction that creates the
    // index has not committed, so they do not see it at all.
    std::optional<IndexStateFlags> flags_while_blocked;
  };
  const IndexStateFlags kLiveAndReady{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady};
  const std::vector<Phase> phases = {
      {"indislive", Block::kPgPhase, Failover::kStepDown,
       "blocking index state change indislive=true", std::nullopt},
      {"indisready", Block::kPgPhase, Failover::kStepDown,
       "blocking index state change indisready=true", IndexStateFlags{IndexStateFlag::kIndIsLive}},
      // Blocked before the BackfillIndex request is sent.
      {"backfill", Block::kPgPhase, Failover::kStepDown, "blocking concurrent index backfill",
       kLiveAndReady},
      {"backfill request", Block::kBackfillRequest, Failover::kStepDown,
       "blocking concurrent index backfill", kLiveAndReady},
      // Unlike stepdown, killing the leader loses the BackfillIndex RPC response, so the client
      // resends the request to the new leader, which finds the index at DO_BACKFILL.
      {"resent backfill request", Block::kBackfillRequest, Failover::kKill,
       "blocking concurrent index backfill", kLiveAndReady},
      {"master backfill", Block::kMasterBackfill, Failover::kStepDown, "", kLiveAndReady},
      {"postbackfill", Block::kPgPhase, Failover::kStepDown,
       "blocking operations after concurrent index backfill", kLiveAndReady},
      {"indisvalid", Block::kPgPhase, Failover::kStepDown,
       "blocking index state change indisvalid=true", kLiveAndReady},
  };
  int index_suffix = 0;
  for (const auto& phase : phases) {
    const std::string index_name = Format("$0_$1", kIndexName, index_suffix++);
    LOG(INFO) << "Testing master failover while blocked at " << phase.name;
    ASSERT_OK(cluster_->SetFlagOnMasters(
        "TEST_block_do_backfill", phase.block == Block::kPgPhase ? "false" : "true"));
    // kBackfillRequest is held at backfill first, so the slowdown set below catches only the
    // request's alter and not the one that adds the index.
    const std::string pg_phase =
        phase.block == Block::kPgPhase ? phase.name
        : phase.block == Block::kBackfillRequest ? "backfill" : "none";
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", pg_phase));
    std::optional<LogWaiter> log_waiter;
    if (!phase.log_msg.empty()) {
      log_waiter.emplace(tablet_servers, phase.log_msg);
    }

    TestThreadHolder thread_holder;
    // Runs before the holder joins the create thread, so an assertion that fires while the thread
    // is blocked fails the test instead of hanging it.
    auto unblock = ScopeExit([this] {
      WARN_NOT_OK(
          cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"), "unblock master");
      WARN_NOT_OK(
          cluster_->SetFlagOnMasters("TEST_slowdown_alter_table_rpcs_ms", "0"), "unblock alter");
      WARN_NOT_OK(
          cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"), "unblock pg");
    });
    thread_holder.AddThreadFunctor([this, &index_name] {
      LOG(INFO) << "Begin create thread";
      auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      ASSERT_OK(create_conn.ExecuteFormat(
          "CREATE INDEX $0 ON $1 (i ASC)", index_name, kTableName));
    });
    ExternalMaster* request_leader = nullptr;
    switch (phase.block) {
      case Block::kPgPhase:
        ASSERT_OK(log_waiter->WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
        break;
      case Block::kBackfillRequest: {
        ASSERT_OK(log_waiter->WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
        // The leader logs the slowed alter after persisting DO_BACKFILL and before responding.  A
        // client permission read cannot find this window: GetTableSchema reports the fully applied
        // index map while the alter is in progress.  The slowdown only has to outlast the wait and
        // failover below, and it counts against the fixture's 30 s client timeout on the whole
        // BackfillIndex call, so it does not scale with kTimeMultiplier.
        request_leader = cluster_->GetLeaderMaster();
        ASSERT_OK(cluster_->SetFlag(request_leader, "TEST_slowdown_alter_table_rpcs_ms", "10000"));
        LogWaiter alter_waiter(request_leader, "before sending async alter table request");
        ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
        ASSERT_OK(alter_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
        break;
      }
      case Block::kMasterBackfill:
        ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));
        break;
    }

    switch (phase.failover) {
      case Failover::kKill: {
        LOG(INFO) << "Killing the master leader while blocked at " << phase.name;
        ASSERT_NE(request_leader, nullptr);
        request_leader->Shutdown();
        // Left to themselves, the followers take seconds to notice the dead leader and elect a new
        // one, long enough for a tserver's ysql operation lease to expire, which kills every
        // postgres session, the one running CREATE INDEX included.  Force the election on a
        // follower as soon as the leader is dead instead, and keep forcing it until a surviving
        // master leads, since a forced election can still fail, for example when its RPC is lost.
        // A follower whose log is behind the other's is denied the vote however often it asks, and
        // no master appends an entry while none leads, so force the election on the follower whose
        // log is ahead.
        ExternalMaster* follower = nullptr;
        OpId follower_opid;
        for (size_t i = 0; i < cluster_->num_masters(); ++i) {
          ExternalMaster* candidate = cluster_->master(i);
          if (candidate == request_leader) {
            continue;
          }
          auto proxy = std::make_shared<consensus::ConsensusServiceProxy>(
              &cluster_->proxy_cache(), candidate->bound_rpc_addr());
          OpIdPB opid_pb;
          ASSERT_OK(itest::GetLastOpIdForMasterReplica(
              proxy, master::kSysCatalogTabletId, candidate->uuid(), consensus::RECEIVED_OPID,
              10s * kTimeMultiplier, &opid_pb));
          auto opid = OpId::FromPB(opid_pb);
          LOG(INFO) << "Master " << i << " last received " << opid;
          if (follower == nullptr || opid > follower_opid) {
            follower = candidate;
            follower_opid = opid;
          }
        }
        ASSERT_NE(follower, nullptr);
        ASSERT_OK(WaitFor(
            [this, follower]() -> Result<bool> {
              // Force an election before looking for a leader, since GetLeaderMasterIndex blocks
              // until a master leader is ready or its 5 s deadline passes.
              WARN_NOT_OK(cluster_->StartElection(follower), "Start election");
              return cluster_->GetLeaderMasterIndex().ok();
            },
            60s * kTimeMultiplier, "Wait for a new master leader", 1s /* initial_delay */,
            1.0 /* delay_multiplier */));
        // Back as a follower with its startup flags.  The unblock below sets every flag on every
        // master again.
        ASSERT_OK(request_leader->Restart());
        break;
      }
      case Failover::kStepDown: {
        LOG(INFO) << "Doing master leader stepdown while blocked at " << phase.name;
        tserver::TabletServerErrorPB::Code error_code;
        ASSERT_OK(cluster_->StepDownMasterLeader(&error_code));
        break;
      }
    }
    // The failover neither advanced nor aborted the build.
    if (phase.flags_while_blocked) {
      ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(index_name, *phase.flags_while_blocked)));
    } else {
      const auto flags = GetIndexStateFlags(index_name);
      ASSERT_NOK(flags);
      ASSERT_TRUE(flags.status().IsNotFound()) << flags.status();
    }

    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_slowdown_alter_table_rpcs_ms", "0"));
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
    thread_holder.JoinAll();

    const std::string query = Format("SELECT count(*) FROM $0 WHERE i > 0", kTableName);
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(query)), kNumRows);
    ASSERT_OK(conn_->ExecuteFormat("DROP INDEX $0", index_name));
  }
}

// Make sure that a tablet schema version report arriving during backfill does not strand the
// backfill across a master leader change.  The report moves the indexed table out of ALTERING, and
// the new master leader has to resume the backfill anyway.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ----------------------
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill
//     - get safe time for read
//                                                tablet leader stepdown
//                                                - new leader reports schema version
//                                                master leader stepdown
TEST_P(PgIndexBackfillMultiMaster, BackfillResumesAfterMasterFailover) {
  // The leader balancer can move the tablet leader back right after the stepdown below.
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  // 1. Create a single-tablet table and start CREATE INDEX on a separate thread.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int, PRIMARY KEY (i)) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));

  const auto table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseName, kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
    LOG(INFO) << "Done create thread";
  });

  // 2. Wait for backfill safe time, at which point the backfill is blocked by
  //    TEST_block_do_backfill.
  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

  // 3. Step down the tablet leader so the new leader reports its schema version to the master
  //    while the backfill is in progress.
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  const auto tablet_id = tablets[0].tablet_id();
  const auto old_leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  ASSERT_OK(cluster_->CallYbAdmin({"leader_stepdown", tablet_id}));
  ASSERT_OK(WaitFor(
      [this, &tablet_id, old_leader_idx]() -> Result<bool> {
        auto leader_idx = cluster_->GetTabletLeaderIndex(tablet_id);
        return leader_idx.ok() && *leader_idx != old_leader_idx;
      },
      30s * kTimeMultiplier, "Wait for tablet leader to change"));

  // 4. Wait for the report to take the indexed table out of ALTERING.  This is the precondition
  //    for the bug: the state that the resume path used to key off of is gone.
  ASSERT_OK(WaitFor(
      [&client, &table_id]() -> Result<bool> {
        bool alter_in_progress = true;
        RETURN_NOT_OK(client->IsAlterTableInProgress(kYBTableName, table_id, &alter_in_progress));
        return !alter_in_progress;
      },
      60s * kTimeMultiplier, "Wait for indexed table to leave ALTERING"));

  // 5. Fail the backfill over to a new master leader.
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());

  // 6. Unblock the backfill and join the create thread.  The new master leader has to resume the
  //    backfill for CREATE INDEX to return.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.JoinAll();

  // 7. The index is usable.
  const std::string query = Format("SELECT i FROM $0 WHERE i = 1", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(query)), 1);
}

// Checks that backfill chunks carry the CREATE INDEX statement's origination time even when the
// master leader fails over after moving the index to DO_BACKFILL but before creating the backfill
// job.
TEST_P(PgIndexBackfillMultiMaster, BackfillCarriesOriginationAfterMasterFailoverBeforeLaunch) {
  // The fixture starts every master with TEST_block_do_backfill set, so the backfill will be held
  // until the test unblocks it.

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int, PRIMARY KEY (i)) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 10)", kTableName));

  // Slow master's alters to the tablets.  Master creates the backfill job only after the tablets
  // apply the DO_BACKFILL alter, so this lets us fail over the leader after it writes DO_BACKFILL
  // but before it creates the job.  The delay only has to outlast the waits and failover below, and
  // master sleeps it inside the BackfillIndex call, which counts against the fixture's 30 s client
  // timeout, so it does not scale with kTimeMultiplier.
  const auto kAlterDelay = MonoDelta::FromSeconds(10);
  ASSERT_OK(cluster_->SetFlagOnMasters(
      "TEST_slowdown_alter_table_rpcs_ms", AsString(kAlterDelay.ToMilliseconds())));

  TestThreadHolder thread_holder;
  auto backfill_unblocker_guard = ScopeExit([this] {
    WARN_NOT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"), "unblock masters");
  });
  auto reset_alter_delay = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnMasters("TEST_slowdown_alter_table_rpcs_ms", "0"), "reset alter delay");
  });
  auto* old_leader = cluster_->GetLeaderMaster();
  constexpr auto kAlterSleepMessage = "before sending async alter table request";
  LogWaiter index_added_waiter(old_leader, kAlterSleepMessage);
  thread_holder.AddThreadFunctor([this] {
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(PinOriginationTime(create_conn, kPinnedOriginationTime));
    ASSERT_OK(
        create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  // Wait for the old leader to move the index to DO_BACKFILL by waiting for it to start its second
  // alter.  The first alter adds the index and the second, sent after the index state is moved on
  // master, updates the tablet's copy of the index state.  The table has one tablet, so each alter
  // logs the sleep once.
  ASSERT_OK(index_added_waiter.WaitFor(kAlterDelay * 3 * kTimeMultiplier));
  // A daemon has one log listener, so each LogWaiter on old_leader replaces the one before it.
  LogWaiter do_backfill_written_waiter(old_leader, kAlterSleepMessage);
  ASSERT_OK(do_backfill_written_waiter.WaitFor(kAlterDelay * 3 * kTimeMultiplier));

  // Fail over while the old leader is still asleep (due to TEST_block_do_backfill) before sending
  // that alter, so it has not created the backfill job and the new leader must;
  // old_leader_started_backfill_waiter shows the old leader never starts one.
  constexpr auto kStartBackfillMessage = "StartBackfillingData starting backfill";
  LogWaiter old_leader_started_backfill_waiter(old_leader, kStartBackfillMessage);
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_slowdown_alter_table_rpcs_ms", "0"));
  auto* new_leader = cluster_->GetLeaderMaster();

  // Wait for backfill job to be created and saved.
  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

  // Let only the new leader run the backfill, and check that it carries the pinned origination
  // time.
  ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet=1"));
  BackfillOriginationCollector collector(cluster_->tserver_daemons());
  ASSERT_OK(cluster_->SetFlag(new_leader, "TEST_block_do_backfill", "false"));
  ASSERT_OK(CheckBackfillOriginations(collector, {{kIndexName, kPinnedOriginationTime}}));

  thread_holder.JoinAll();
  ASSERT_FALSE(old_leader_started_backfill_waiter.IsEventOccurred());
}

// Checks that backfill chunks carry the CREATE INDEX statement's origination time even when the
// master leader fails over after creating the backfill job but before running it.
TEST_P(PgIndexBackfillMultiMaster, BackfillCarriesOriginationAfterMasterFailover) {
  // The fixture starts every master with TEST_block_do_backfill set, so the backfill is held
  // until the test unblocks it.

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (i int, PRIMARY KEY (i)) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 10)", kTableName));

  TestThreadHolder thread_holder;
  auto backfill_unblocker_guard = ScopeExit([this] {
    WARN_NOT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"), "unblock masters");
  });
  thread_holder.AddThreadFunctor([this] {
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(PinOriginationTime(create_conn, kPinnedOriginationTime));
    ASSERT_OK(
        create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  // The backfill job's read time is saved in the job, so waiting for it shows the job is saved.
  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  auto* new_leader = cluster_->GetLeaderMaster();

  // With the backfill held on every master, let only the new leader run it, and check that it
  // carries the pinned origination time.
  ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet=1"));
  BackfillOriginationCollector collector(cluster_->tserver_daemons());
  ASSERT_OK(cluster_->SetFlag(new_leader, "TEST_block_do_backfill", "false"));
  ASSERT_OK(CheckBackfillOriginations(collector, {{kIndexName, kPinnedOriginationTime}}));
  thread_holder.JoinAll();
}

// The uniqueness-check mode is selected once, persisted in BackfillJobPB, and immutable for
// the job's lifetime. Select SKIP_ALL via the master-side test override, verify the persisted
// job carries it, then clear the override and fail the leader over while backfill is blocked.
// The new leader resumes the job from persisted state: if it wrongly re-selected the mode it
// would now pick CHECK_ALL and fail the build on the pre-existing duplicates with the
// foreground "duplicate key" error; a job that stayed SKIP_ALL instead derives the write mode
// from the re-activated ordering generation and reaches deferred verification, which reports
// the duplicates.
TEST_P(PgIndexBackfillMultiMaster, UniqueCheckModePersistedAcrossMasterFailover) {
  ASSERT_OK(cluster_->SetFlagOnMasters(
      "TEST_ysql_index_backfill_unique_check_mode", "skip_all"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1), (2, 1)", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    // Reaches the verification phase only if the resumed job still runs SKIP_ALL after
    // failover; the (default-on) fail-closed gate then reports the duplicates.
    const auto status = create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (b ASC)", kIndexName, kTableName);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(
        status.message().ToBuffer(), "verification did not pass: VERIFY_VIOLATION");
  });
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin master leader stepdown thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // The selected mode is persisted with the job.
    auto client = ASSERT_RESULT(cluster_->CreateClient());
    const auto table_id = ASSERT_RESULT(GetTableIdByTableName(
        client.get(), kYBTableName.namespace_name(), kYBTableName.table_name()));
    auto job = ASSERT_RESULT(GetBackfillJobs(cluster_.get(), table_id));
    ASSERT_EQ(job.unique_index_backfill_mode(),
              master::UniqueIndexBackfillMode::UNIQUE_INDEX_BACKFILL_SKIP_ALL);
    // SKIP_ALL jobs carry a fingerprint key, and GetBackfillJobs must scrub it: the key is
    // a master/tserver secret, never handed to RPC callers -- not even the admin sys-catalog
    // dump, which otherwise renders the table entry verbatim.
    ASSERT_TRUE(job.verification_fingerprint_key().empty());
    {
      master::DumpSysCatalogEntriesRequestPB dump_req;
      master::DumpSysCatalogEntriesResponsePB dump_resp;
      dump_req.set_entry_type(master::SysRowEntryType::TABLE);
      dump_req.set_entity_id_filter(table_id);
      rpc::RpcController rpc;
      rpc.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
      ASSERT_OK(cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>().DumpSysCatalogEntries(
          dump_req, &dump_resp, &rpc));
      ASSERT_FALSE(dump_resp.has_error()) << dump_resp.error().ShortDebugString();
      ASSERT_EQ(dump_resp.entries_size(), 1);
      ASSERT_STR_CONTAINS(dump_resp.entries(0).pb_debug_string(), "backfill_jobs");
      ASSERT_STR_NOT_CONTAINS(
          dump_resp.entries(0).pb_debug_string(), "verification_fingerprint_key");
    }

    // Clear the selection override everywhere before the failover, so a (wrong) re-selection
    // on the new leader would produce CHECK_ALL.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_ysql_index_backfill_unique_check_mode", ""));
    auto resume_waiter = cluster_->GetMasterLogWaiter(
        "Resuming backfill job with persisted unique-index backfill mode "
        "UNIQUE_INDEX_BACKFILL_SKIP_ALL");

    LOG(INFO) << "Doing master leader stepdown";
    tserver::TabletServerErrorPB::Code error_code;
    ASSERT_OK(cluster_->StepDownMasterLeader(&error_code));
    ASSERT_OK(resume_waiter.WaitFor(60s * kTimeMultiplier));

    // Unblock DoBackfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();
}

// The persisted job owns the ordering-generation release: the funnel updates the index
// permissions, then releases the generation on every index tablet and only clears the job once
// every tablet acknowledged. Pause the leader between the permission update and the release,
// fail it over, and the new leader must resume the job, re-drive the release, and clear the
// job -- no tablet is left holding its retention barrier.
TEST_P(PgIndexBackfillMultiMaster, OrderingGenerationReleaseResumesAcrossMasterFailover) {
  ASSERT_OK(cluster_->SetFlagOnMasters(
      "TEST_ysql_index_backfill_unique_check_mode", "skip_all"));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, 50) g", kTableName));

  // Pause only the current leader: the next leader must not inherit the pause.
  auto* leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(
      leader, "TEST_pause_index_backfill_ordering_generation_release", "true"));
  LogWaiter paused_waiter(
      leader, "Pausing due to flag TEST_pause_index_backfill_ordering_generation_release");

  thread_holder_.AddThreadFunctor([this] {
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (b HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  });
  // The fixture blocks DoBackfill; this test wants the build to run and pause at the release.
  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  ASSERT_OK(paused_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));

  // Permissions are already READ_WRITE_AND_DELETE, so CREATE INDEX returns; the job is still
  // persisted because release has not happened.
  thread_holder_.JoinAll();
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(
      client.get(), kYBTableName.namespace_name(), kYBTableName.table_name()));
  ASSERT_OK(GetBackfillJobs(cluster_.get(), table_id));

  std::vector<ExternalDaemon*> other_masters;
  for (size_t i = 0; i < cluster_->num_masters(); ++i) {
    if (cluster_->master(i) != leader) {
      other_masters.push_back(cluster_->master(i));
    }
  }
  // One log listener per daemon: the release line is only reachable through the resumed job
  // ("All job indexes already backfilled; resuming the completion phase"), so waiting for it
  // covers both.
  LogWaiter released_waiter(other_masters, "Ordering generation released on all index tablets");

  tserver::TabletServerErrorPB::Code error_code;
  ASSERT_OK(cluster_->StepDownMasterLeader(&error_code));

  // The new leader resumes the persisted job with nothing left to backfill, re-drives the
  // release, and clears the job.
  ASSERT_OK(released_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto job = GetBackfillJobs(cluster_.get(), table_id);
        return !job.ok() && job.status().IsNotFound();
      },
      MonoDelta::FromSeconds(60) * kTimeMultiplier, "backfill job to be cleared after release"));
  ASSERT_OK(CheckIndexConsistency(kIndexName));
}

// Override the index backfill test class to use colocated tables.
class PgIndexBackfillColocated : public PgIndexBackfillTest {
 public:
  void SetUp() override {
    LibPqTestBase::SetUp();

    PGConn conn_init = ASSERT_RESULT(Connect());
    ASSERT_OK(conn_init.ExecuteFormat("CREATE DATABASE $0 WITH colocated = true", kColoDbName));

    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kColoDbName)));
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillColocated, ::testing::Bool());

// Make sure that backfill works when colocation is on.
TEST_P(PgIndexBackfillColocated, ColocatedSimple) {
  TestSimpleBackfill();
}

// A pending intent on a later key of the same index must not stall unique-index backfill.
//
// The index has to exist and be past WRITE_AND_DELETE before the insert, or the insert does not
// write an index intent. The insert's hash must be greater than the key being backfilled, and
// both keys must share one tablet, so the forward intent scan from that key reaches it.
class PgBackfillOtherIndexKeyIntentTest : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    // The stuck status-cache loop otherwise runs until max(client_read_write_timeout_ms, 600s).
    options->extra_tserver_flags.push_back("--ysql_client_read_write_timeout_ms=8000");
  }
};

INSTANTIATE_TEST_CASE_P(, PgBackfillOtherIndexKeyIntentTest, ::testing::Bool());

TEST_P(PgBackfillOtherIndexKeyIntentTest, UniqueBackfillIgnoresOtherIndexKeyIntent) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (k int PRIMARY KEY, v int) SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kTableName));

  const int later_v = ASSERT_RESULT(conn_->FetchRow<int32_t>(
      "SELECT i FROM generate_series(11, 10000) i "
      "WHERE yb_hash_code(i) > yb_hash_code(10) LIMIT 1"));
  const int before_v = ASSERT_RESULT(conn_->FetchRow<int32_t>(
      "SELECT i FROM generate_series(11, 10000) i "
      "WHERE yb_hash_code(i) < yb_hash_code(10) LIMIT 1"));

  thread_holder_.AddThreadFunctor([this] {
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (v HASH) SPLIT INTO 1 TABLETS", kIndexName, kTableName));
  });

  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

  PGConn holder = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(holder.Execute("BEGIN"));
  ASSERT_OK(holder.ExecuteFormat("INSERT INTO $0 VALUES (2, $1)", kTableName, later_v));
  ASSERT_OK(holder.ExecuteFormat("INSERT INTO $0 VALUES (3, $1)", kTableName, before_v));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.JoinAll();

  ASSERT_OK(holder.Execute("COMMIT"));

  const std::string query = Format("SELECT k FROM $0 WHERE v = 10", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(query)), 1);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(
      Format("SELECT k FROM $0 WHERE v = $1", kTableName, before_v))), 3);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(
      Format("SELECT k FROM $0 WHERE v = $1", kTableName, later_v))), 2);
}

// Make sure that backfill works when there are multiple colocated tables.
TEST_P(PgIndexBackfillColocated, ColocatedMultipleTables) {
  // Create two tables with the index on the second table.
  const std::string kOtherTable = "yyy";
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kOtherTable));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100)", kOtherTable));

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (200)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (300)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX ON $0 (i ASC)", kTableName));

  // Index scan to verify contents of index table.
  const std::string query = Format("SELECT COUNT(*) FROM $0 WHERE i > 0", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  auto count = ASSERT_RESULT(conn_->FetchRow<PGUint64>(query));
  ASSERT_EQ(count, 2);
}

// Test that retain_delete_markers is properly set after index backfill for a colocated table.
TEST_P(PgIndexBackfillColocated, ColocatedRetainDeleteMarkers) {
  TestRetainDeleteMarkers(kColoDbName);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/19731.
TEST_P(PgIndexBackfillColocated, ColocatedRetainDeleteMarkersRecovery) {
  TestRetainDeleteMarkersRecovery(kColoDbName, false /* use_multiple_requests */);
}
TEST_P(PgIndexBackfillColocated, ColocatedRetainDeleteMarkersRecoveryViaSeveralRequests) {
  TestRetainDeleteMarkersRecovery(kColoDbName, true /* use_multiple_requests */);
}

// Verify that BackfillIndex RPC returns an error (not a crash) when indexed_table_id references
// a colocated table that does not exist in the tablet metadata.
// Without the fix, this causes CHECK failure in RaftGroupMetadata::index_map().
TEST_P(PgIndexBackfillColocated, ColocatedBackfillIndexMissingTableNoCrash) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));

  auto table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kColoDbName, kTableName));

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_GE(tablets.size(), 1);
  const auto& tablet_id = tablets[0].tablet_id();
  auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto ts = cluster_->tablet_server(leader_idx);
  tserver::TabletServerAdminServiceProxy admin_proxy(
      &cluster_->proxy_cache(), ts->bound_rpc_addr());

  // Send a BackfillIndex RPC with a nonexistent indexed_table_id.
  // Without the fix, this crashes the tserver via CHECK_RESULT in index_map().
  const std::string kBogusTableId = "deadbeefdeadbeefdeadbeefdeadbeef";
  tserver::BackfillIndexRequestPB req;
  tserver::BackfillIndexResponsePB resp;
  req.set_tablet_id(tablet_id);
  req.set_dest_uuid(ts->uuid());
  req.set_indexed_table_id(kBogusTableId);
  req.set_schema_version(0);
  req.set_read_at_hybrid_time(0);
  auto* idx = req.add_indexes();
  idx->set_table_id("deadbeefdeadbeefdeadbeefdeadbeee");
  idx->set_indexed_table_id(kBogusTableId);
  rpc::RpcController rpc;
  rpc.set_timeout(30s * kTimeMultiplier);
  auto status = admin_proxy.BackfillIndex(req, &resp, &rpc);
  // The RPC itself should succeed (no transport error), but the response should carry an error
  // indicating the table was not found.
  ASSERT_OK(status);
  ASSERT_TRUE(resp.has_error()) << "Expected error in BackfillIndex response";
  ASSERT_EQ(resp.error().code(), tserver::TabletServerErrorPB::TABLET_NOT_FOUND)
      << "Expected TABLET_NOT_FOUND error, got: " << resp.error().DebugString();
  LOG(INFO) << "BackfillIndex correctly returned error for missing table: "
            << resp.error().DebugString();
}

// Simulate the race between colocated table drop and index backfill.
// Blocks the tserver's BackfillIndex RPC right before index_map() lookup, then drops the indexed
// table so that the REMOVE_TABLE ChangeMetadata removes it from the colocated tablet's metadata.
// When unblocked, the tserver calls index_map() on the now-missing table.
// Without the fix (VERIFY_RESULT in index_map), this crashes the tserver via CHECK_RESULT.
class PgIndexBackfillColocatedBlockBeforeIndexMap : public PgIndexBackfillColocated {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillColocated::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--TEST_block_backfill_before_index_map=true");
    // The PG backend's CREATE INDEX wait loop uses backfill_index_client_rpc_timeout_ms as its
    // deadline, whose default (24h in release) is too large for a unit test.
    options->extra_tserver_flags.push_back("--backfill_index_client_rpc_timeout_ms=30000");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillColocatedBlockBeforeIndexMap, ::testing::Bool());

TEST_P(PgIndexBackfillColocatedBlockBeforeIndexMap, ColocatedDropTableDuringBackfillNoCrash) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));

  std::vector<ExternalDaemon*> tablet_servers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    tablet_servers.push_back(cluster_->tablet_server(i));
  }
  LogWaiter log_waiter(tablet_servers, "Blocking BackfillIndex before index_map lookup");

  // conn_ should be used by at most one thread for thread safety.
  // Thread 1: CREATE INDEX -- the tserver will block before index_map.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create index thread";
    auto create_conn = ASSERT_RESULT(ConnectToDB(kColoDbName));
    const auto status = create_conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName);
    LOG(INFO) << "CREATE INDEX finished with status: " << status;
    ASSERT_TRUE(
        EnableTableLocks() ? HasClientTimedOut(status) : HasObjectNotFound(status)) << status;
  });

  // Wait for the BackfillIndex RPC to arrive at a tserver and block at the flag.
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(60) * kTimeMultiplier));

  // Drop the table via SQL. During the backfill wait phase the PG backend for CREATE INDEX has
  // committed its catalog transaction and released locks, so DROP TABLE can acquire the
  // necessary AccessExclusiveLock. The master processes the deletion and sends REMOVE_TABLE
  // ChangeMetadata to the colocated tablet, removing the indexed table from metadata.
  LOG(INFO) << "Dropping table while tserver is blocked before index_map lookup...";
  ASSERT_OK(conn_->ExecuteFormat("DROP TABLE $0", kTableName));
  LOG(INFO) << "Table dropped";

  // Unblock tserver -- it will now call index_map() on the removed table.
  LOG(INFO) << "Unblocking tserver...";
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_block_backfill_before_index_map", "false"));

  thread_holder_.JoinAll();

  // The critical assertion: no tserver crashed due to the missing table.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    ASSERT_TRUE(cluster_->tablet_server(i)->IsProcessAlive())
        << "Tserver " << i << " crashed";
  }
}

// Verify in-progress CREATE INDEX command's entry in pg_stat_progress_create_index.
TEST_P(PgIndexBackfillBlockIndisreadyAndDoBackfill, PgStatProgressCreateIndexPhase) {
  constexpr int kNumRows = 10;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseInitializing));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseBackfilling));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.Stop();
}

// Verify in-progress CREATE INDEX command's entries are only partially visible to users that
// do not have the appropriate role membership.
TEST_P(PgIndexBackfillBlockDoBackfill, PgStatProgressCreateIndexPermissions) {
  constexpr int kNumRows = 10;
  constexpr auto kUserOne = "user1";
  constexpr auto kUserTwo = "user2";

  ASSERT_OK(conn_->ExecuteFormat("CREATE USER $0", kUserOne));
  ASSERT_OK(conn_->ExecuteFormat("CREATE USER $0", kUserTwo));
  ASSERT_OK(conn_->ExecuteFormat("GRANT CREATE ON SCHEMA public TO $0", kUserOne));

  auto user_one_read_conn = ASSERT_RESULT(ConnectToDBAsUser(kDatabaseName, kUserOne));
  auto user_two_read_conn = ASSERT_RESULT(ConnectToDBAsUser(kDatabaseName, kUserTwo));

  ASSERT_OK(user_one_read_conn.ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(user_one_read_conn.ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    auto user_one_create_index_conn = ASSERT_RESULT(ConnectToDBAsUser(kDatabaseName, kUserOne));
    ASSERT_OK(user_one_create_index_conn.ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName));
  });

  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseBackfilling));
  // Assert that the new user that isn't a superuser but the owner can see the values
  // for the selected columns.
  constexpr auto query = "SELECT relid, command, phase, tuples_done, tuples_total"
      " FROM pg_stat_progress_create_index";
  auto fetch_nulls = [](PGConn* conn) -> Result<std::tuple<bool, bool, bool, bool, bool>> {
    const auto values = VERIFY_RESULT((conn->FetchRow<
        std::optional<PGOid>, std::optional<std::string>, std::optional<std::string>,
        std::optional<int64_t>, std::optional<int64_t>>(query)));
    return std::apply(
        [](const auto&... args) { return std::make_tuple(!args.has_value()...); },
        values);
  };
  auto nulls = ASSERT_RESULT(fetch_nulls(&user_one_read_conn));
  auto expected_nulls =
      decltype(nulls){false, false, false, false, false};
  // Assert that superuser can see the values for the selected columns.
  ASSERT_EQ(nulls, expected_nulls);
  nulls = ASSERT_RESULT(fetch_nulls(conn_.get()));
  ASSERT_EQ(nulls, expected_nulls);
  // Assert that the new user that isn't a superuser or the owner cannot see the values
  // for the selected columns.
  nulls = ASSERT_RESULT(fetch_nulls(&user_two_read_conn));
  expected_nulls =
      decltype(nulls){true, true, true, true, true};
  ASSERT_EQ(nulls, expected_nulls);
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.Stop();
}

// Verify in-progress CREATE INDEX command's entry in pg_stat_progress_create_index is only
// visible to the local node.
TEST_P(PgIndexBackfillBlockDoBackfill, PgStatProgressCreateIndexMultiNode) {
  constexpr int kNumRows = 10;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat("CREATE INDEX ON $0 (i)", kTableName));
  });

  // Verify that entry is visible to local node (if it isn't this WaitFor will time-out).
  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseBackfilling));
  // Connect to a different node.
  pg_ts = cluster_->tablet_server(1);
  auto different_node_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  // Verify that the entry is not visible on this node.
  auto res = ASSERT_RESULT(different_node_conn.Fetch(
      "SELECT * FROM pg_stat_progress_create_index"));
  ASSERT_EQ(PQntuples(res.get()), 0);
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.Stop();
}

// Verify in-progress CREATE INDEX command's entry's "tuples_done" field in
// pg_stat_progress_create_index is stable and returns the same values for multiple
// calls within the same transaction.
TEST_P(PgIndexBackfillBlockDoBackfill, PgStatProgressCreateIndexCheckVolatility) {
  constexpr int kNumRows = 10;

  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseBackfilling));
  ASSERT_OK(conn_->ExecuteFormat("BEGIN"));
  // Get number of tuples done.
  constexpr auto index_progress_query =
      "SELECT phase, tuples_done FROM pg_stat_progress_create_index";
  // Assert that the number of tuples done is 0 (as we have blocked the backfill).
  auto res = ASSERT_RESULT(conn_->Fetch(index_progress_query));
  ASSERT_EQ(ASSERT_RESULT(GetValue<PGUint64>(res.get(), 0, 1)), 0);
  // Unblock backfill to change the actual number of tuples done.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.JoinAll();
  // Assert that the phase is still "backfilling" and that the number of tuples done is still 0
  // within this txn.
  res = ASSERT_RESULT(conn_->Fetch(index_progress_query));
  ASSERT_EQ(ASSERT_RESULT(GetValue<std::string>(res.get(), 0, 0)), kPhaseBackfilling);
  ASSERT_EQ(ASSERT_RESULT(GetValue<PGUint64>(res.get(), 0, 1)), 0);
  ASSERT_OK(conn_->ExecuteFormat("COMMIT"));
}

// Verify in-progress CREATE INDEX commands' entries in pg_stat_progress_create_index
// for concurrent gin, partial, include indexes and non-concurrent indexes.
TEST_P(PgIndexBackfillTest,
       YB_DISABLE_TEST_IN_TSAN(PgStatProgressCreateIndexCheckIndexTypes)) {
  constexpr int64_t kNumRows = 100;
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, t text, v tsvector)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1), 'a', to_tsvector('simple', 'filler'))",
      kTableName, kNumRows));
  ASSERT_OK(conn_->ExecuteFormat("ANALYZE $0", kTableName));
  ASSERT_EQ(
      ASSERT_RESULT(conn_->FetchRow<float>(
        Format("SELECT reltuples FROM pg_class WHERE relname='$0'", kTableName))),
      kNumRows);

  const std::array<std::string, 4> create_index_stmts = {
      Format("CREATE INDEX CONCURRENTLY ON $0 USING gin (v)", kTableName),
      Format("CREATE INDEX CONCURRENTLY ON $0 (i) WHERE i < 50", kTableName),
      Format("CREATE INDEX CONCURRENTLY ON $0 (i) INCLUDE (t)", kTableName),
      Format("CREATE INDEX NONCONCURRENTLY ON $0 (i)", kTableName)
  };
  constexpr auto cols = "datname, phase, command, tuples_total, tuples_done";

  for (auto& stmt : create_index_stmts) {
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "postbackfill"));
    thread_holder_.AddThreadFunctor([this, &stmt] {
      LOG(INFO) << "Begin create thread";
      auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      ASSERT_OK(create_conn.Execute(stmt));
    });
    bool nonconcurrently = false;
    if (stmt.find("NONCONCURRENTLY") != std::string::npos) {
      nonconcurrently = true;
    }
    ASSERT_OK((WaitForIndexProgressOutput(
        cols,
        std::make_tuple(kDatabaseName, kPhaseBackfilling,
                        nonconcurrently ? kCommandNonconcurrently : kCommandConcurrently,
                        kNumRows, kNumRows))));
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
    thread_holder_.JoinAll();
  }
}

// Verify in-progress CREATE INDEX commands' entries in pg_stat_progress_create_index
// for partitioned indexes.
TEST_P(PgIndexBackfillTest,
       YB_DISABLE_TEST_IN_TSAN(PgStatProgressCreateIndexPartitioned)) {
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  constexpr int64_t kNumPartitions = 3;
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int) PARTITION BY RANGE(i)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
    "CREATE TABLE $0_1 PARTITION OF $0 FOR VALUES FROM (1) TO (31)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0_2 PARTITION OF $0 FOR VALUES FROM (31) TO (61)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0_3 PARTITION OF $0 DEFAULT", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (generate_series(1, 90))", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("ANALYZE $0", kTableName));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    // Note: concurrent create index on partitioned tables is not supported - we build
    // the index non-concurrently.
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE INDEX NONCONCURRENTLY $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  constexpr auto cols =
      "datname, command, phase, tuples_done, tuples_total, partitions_total, partitions_done";
  // Verify entries for the partitioned indexes.
  for (int64_t i = 0; i < kNumPartitions; ++i) {
    ASSERT_OK((WaitForIndexProgressOutput(
        cols,
        std::make_tuple(kDatabaseName, kCommandNonconcurrently, kPhaseInitializing,
                        static_cast<int64_t>(0), static_cast<int64_t>(30), kNumPartitions, i))));
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "postbackfill"));
    ASSERT_OK(WaitForIndexProgressOutput(
        cols,
        std::make_tuple(kDatabaseName, kCommandNonconcurrently, kPhaseBackfilling,
                        static_cast<int64_t>(30), static_cast<int64_t>(30), kNumPartitions, i)));
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  }
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  thread_holder_.JoinAll();
}

// Verify in-progress CREATE INDEX command's entry in pg_stat_progress_create_index
// for an index created in a different database.
TEST_P(PgIndexBackfillBlockDoBackfill, PgStatProgressCreateIndexDifferentDatabase) {
  constexpr int64_t kNumRows = 10;
  const auto kTestDatabaseName = "test_db"s;

  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0", kTestDatabaseName));
  auto new_db_conn = ASSERT_RESULT(ConnectToDB(kTestDatabaseName));
  ASSERT_OK(new_db_conn.ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(new_db_conn.ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1, $1))", kTableName, kNumRows));
  ASSERT_OK(new_db_conn.ExecuteFormat("ANALYZE $0", kTableName));
  ASSERT_EQ(
      ASSERT_RESULT(new_db_conn.FetchRow<float>(
        Format("SELECT reltuples FROM pg_class WHERE relname='$0'", kTableName))),
      kNumRows);

  thread_holder_.AddThreadFunctor([&new_db_conn] {
    LOG(INFO) << "Begin create thread";
    ASSERT_OK(new_db_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i ASC)", kIndexName, kTableName));
  });

  constexpr auto cols = "datname, phase, command, tuples_total, tuples_done";
  ASSERT_OK(WaitForIndexProgressOutput(
      cols,
      std::make_tuple(kTestDatabaseName, kPhaseBackfilling, kCommandConcurrently, kNumRows,
                      static_cast<int64_t>(0))));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.Stop();
}

// Simulate the following:
//   Session A                                    Session B
//   ------------------------------------         -------------------------------------------
//   CREATE TABLE (a, b, PRIMARY KEY (a))
//   INSERT (1, 1)
//   CREATE UNIQUE INDEX (b)
//   - indislive
//   - indisready
//   - backfill stage
//     - get safe time for read
//                                                BEGIN
//                                                DELETE (1, 1)
//                                                INSERT (3, 1)
//                                                COMMIT
//     - do the actual backfill
//       (sees (1, 1) from before safe time)
//       (sees (3, 1) from after safe time)
//       (both have b=1 -> duplicate key error)
// This test verifies that backfill correctly detects duplicate values when:
// 1. A row with value 'b=1' exists before the safe time
// 2. That row is deleted after the safe time
// 3. A new row with the same value 'b=1' is inserted after the safe time
// The backfill will see both rows and should fail with a duplicate key error.
void PgIndexBackfillBlockDoBackfill::TestDeleteAndInsertSameValue(bool use_single_txn) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    LOG(INFO) << "Creating unique index...";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(
        create_conn.ExecuteFormat("CREATE UNIQUE INDEX $0 ON $1 (b ASC)", kIndexName, kTableName));
  });
  thread_holder_.AddThreadFunctor([this, use_single_txn] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    LOG(INFO) << "Delete row (1, 1) and insert row (3, 1)"
              << (use_single_txn ? " in a single transaction" : " as separate statements");
    if (use_single_txn) {
      ASSERT_OK(conn_->Execute("BEGIN"));
    }
    ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE a = 1", kTableName));
    ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (3, 1)", kTableName));
    if (use_single_txn) {
      ASSERT_OK(conn_->Execute("COMMIT"));
    }

    // It should still be in the backfill stage.
    ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(
        kIndexName, IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady})));

    // Unblock CREATE INDEX waiting to do backfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();

  // Verify the table has only the new row.
  auto result = conn_->FetchRow<int32_t>(Format("SELECT a FROM $0 WHERE b = 1", kTableName));
  ASSERT_OK(result);
  ASSERT_EQ(*result, 3);
}

// DELETE and INSERT in the same transaction (same commit HT, different write_ids).
TEST_P(PgIndexBackfillBlockDoBackfill, DeleteAndInsertSameValueInTxn) {
  TestDeleteAndInsertSameValue(/* use_single_txn= */ true);
}

// DELETE and INSERT as separate statements (different HTs).
TEST_P(PgIndexBackfillBlockDoBackfill, DeleteAndInsertSameValueSeparateStmts) {
  TestDeleteAndInsertSameValue(/* use_single_txn= */ false);
}

// Table starts with multiple rows having the same indexed value b=1:
//   (1, 1), (2, 1), (3, 1)
// After backfill safe time, we delete one of them (3, 1), but the remaining
// rows (1, 1) and (2, 1) still have duplicate b=1. The CREATE UNIQUE INDEX
// should fail because the backfill encounters the duplicate values.
TEST_P(PgIndexBackfillBlockDoBackfill, DuplicatesExistBeforeBackfill) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a int PRIMARY KEY, b int)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 1), (2, 1), (3, 1)", kTableName));

  // conn_ should be used by at most one thread for thread safety.
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    auto status = create_conn.ExecuteFormat(
        "CREATE UNIQUE INDEX $0 ON $1 (b ASC)", kIndexName, kTableName);
    LOG(INFO) << "CREATE INDEX status: " << status;
    // The CREATE INDEX should fail due to duplicate key on b=1.
    ASSERT_NOK(status);
    ASSERT_TRUE(status.message().ToBuffer().find("duplicate") != std::string::npos)
        << "Expected duplicate key error, got: " << status;
  });
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // Delete one of the duplicates, but two remain.
    LOG(INFO) << "Delete row (3, 1)";
    ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE a = 3", kTableName));

    // It should still be in the backfill stage.
    ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(
        kIndexName, IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady})));

    // Unblock CREATE INDEX waiting to do backfill.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });
  thread_holder_.JoinAll();
}

// Override to use YSQL backends manager.
class PgIndexBackfillBackendsManager : public PgIndexBackfillBlockDoBackfill {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillBlockDoBackfill::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--ysql_yb_disable_wait_for_backends_catalog_version=false");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillBackendsManager, ::testing::Bool());

// Make sure transaction is not aborted by getting safe time.  Simulate the following:
//   Session A                                    Session B
//   --------------------------                   ---------------------------------
//   CREATE INDEX
//   - indislive
//   - indisready
//   - backfill
//     - get safe time for read (paused)
//                                                BEGIN
//                                                UPDATE a row of the indexed table
//     - get safe time for read (picked)
//                                                COMMIT
//     - do the actual backfill
//   - indisvalid
// TODO(#19000): enable for TSAN.
TEST_P(PgIndexBackfillBackendsManager, YB_DISABLE_TEST_IN_TSAN(NoAbortTxn)) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int PRIMARY KEY, j int) SPLIT INTO 1 TABLETS",
                                 kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 2), (3, 4)", kTableName));

  // Arm the pause before CREATE INDEX starts: the pause message is logged only once.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_compute_safe_time_for_backfill_read", "true"));
  LogWaiter pause_log_waiter(
      cluster_->GetLeaderMaster(),
      "Pausing due to flag TEST_pause_compute_safe_time_for_backfill_read");

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create thread";
    PGConn create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (j ASC)", kIndexName, kTableName));
  });
  ASSERT_OK(WaitForIndexStateFlags(
      IndexStateFlags{IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady}));
  // Reset connection to eliminate cache/heartbeat-delay issues of indislive=t, indisready=t.
  conn_->Reset();

  // With object locking, CREATE INDEX waits for existing lockers before requesting the backfill,
  // so open the transaction only after that wait, paused just before the read time is picked.
  ASSERT_OK(pause_log_waiter.WaitFor(30s * kTimeMultiplier));

  LOG(INFO) << "Begin txn";
  ASSERT_OK(conn_->Execute("BEGIN"));
  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = 5 WHERE i = 3", kTableName));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_compute_safe_time_for_backfill_read", "false"));
  ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));
  ASSERT_OK(conn_->Execute("COMMIT"));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.Stop();

  LOG(INFO) << "Validate data";
  const std::string query = Format("SELECT * FROM $0 ORDER BY j", kTableName);
  ASSERT_OK(WaitForIndexScan(query));
  auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, int32_t>(query)));
  ASSERT_EQ(rows, (decltype(rows){{1, 2}, {3, 5}}));
}

class PgIndexBackfillReadCommittedBlockIndislive : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
    options->extra_tserver_flags.push_back("--ysql_yb_test_block_index_phase=indislive");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillReadCommittedBlockIndislive, ::testing::Bool());

// Test for https://github.com/yugabyte/yugabyte-db/issues/24313
// Verify that concurrent updates do not leave phantom entries in the index
// Phantom entries were created because inplace index update function did not check if the index
// was ready. The index build procedure wait until "old" transactions (those who don't know about
// the index) are completed before proceeding to "ready" state because update by old transaction may
// prevent proper index update. This happens as follows ("new" transaction thinks the index is
// ready, "old" transaction thinks the index does not exist):
// - "new" transaction changes value in indexed column of record R from 'a' to 'b'.
//   Index key is changed from 'a' to 'b'. Index is being built, the 'a' key may not exist yet, in
//   this case new key is created.
// - "old" transaction changes value in indexed column of record R from 'b' to 'c'.
//   Index key is not updated, it remains 'b'.
// - "new" transaction changes value in indexed column of record R from 'c' to 'd'.
//   The transaction attempts to change the index key from 'c' to 'd'. The key 'c' does not exist
//   in the index, so new key is created. Now index has two keys, 'b' and 'd' pointing to the same
//   record R.
// If index readiness is not checked, any transaction aware of the index acts as "new".
TEST_P(PgIndexBackfillReadCommittedBlockIndislive, PhantomIdxEntry) {
  constexpr int kNumRows = 10;
  const IndexStateFlags index_live_flags{IndexStateFlag::kIndIsLive};
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int, t text)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (generate_series(1, $1), 'a')",
                                 kTableName, kNumRows));
  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create index thread";
    auto create_idx_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_idx_conn.ExecuteFormat("CREATE INDEX $0 ON $1(t)", kIndexName, kTableName));
    LOG(INFO) << "Create index thread has been completed";
  });
  // There's no reliable indicator that index build has stopped before 'indislive' phase, just give
  // the index creation thread some extra time.
  SleepFor(RegularBuildVsSanitizers(5s, 60s));
  auto other_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_FALSE(ASSERT_RESULT(IsAtTargetIndexStateFlags(kIndexName, IndexStateFlags{})));
  LOG(INFO) << "Begin older txn";
  ASSERT_OK(other_conn.Execute("BEGIN"));
  const std::string query = Format("SELECT t FROM $0 WHERE i = $1", kTableName, 1);
  auto rows = ASSERT_RESULT((other_conn.FetchRows<std::string>(query)));
  ASSERT_EQ(rows, (decltype(rows){{"a"}}));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "indisready"));
  ASSERT_OK(WaitForIndexStateFlags(index_live_flags, kIndexName));
  LOG(INFO) << "Update record by newer txn";
  ASSERT_OK(LoggedWaitFor(
      [this]() -> Result<bool> {
        auto s = conn_->ExecuteFormat("UPDATE $0 SET t = 'b' WHERE i = $1", kTableName, 2);
        if (s.ok()) {
          return true;
        }
        SCHECK_STR_CONTAINS(s.message().ToBuffer(), "schema version mismatch");
        return false;
      },
      RegularBuildVsSanitizers(10s, 30s),
      "wait for DML to succeed, ignoring potential schema version mismatch"));
  LOG(INFO) << "Update record by older txn";
  ASSERT_OK(other_conn.ExecuteFormat("UPDATE $0 SET t = 'c' WHERE i = $1", kTableName, 2));
  ASSERT_OK(other_conn.Execute("COMMIT"));
  LOG(INFO) << "Update record by newer txn again";
  ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET t = 'd' WHERE i = $1", kTableName, 2));
  ASSERT_TRUE(ASSERT_RESULT(IsAtTargetIndexStateFlags(kIndexName, index_live_flags)));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  thread_holder_.Stop();
  const std::string count_query = Format("SELECT count(t) FROM $0 WHERE t = 'b'", kTableName);
  ASSERT_OK(WaitForIndexScan(count_query));
  LOG(INFO) << "Check for phantom record";
  auto idx_count = ASSERT_RESULT((conn_->FetchRow<PGUint64>(count_query)));
  ASSERT_EQ(idx_count, 0);
}

class PgIndexBackfillReadCommittedBlockIndisliveBlockDoBackfill :
  public PgIndexBackfillReadCommittedBlockIndislive {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillReadCommittedBlockIndislive::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--TEST_block_do_backfill=true");
  }
};

// TODO(bkolagani): The test relies on transparent query layer retries to succeed. Until
// GHI#24877 is addressed, retries are disabled when table locking feature in on. Run the
// test with table locking enabled after enabling back statement retries.
INSTANTIATE_TEST_CASE_P(,
                        PgIndexBackfillReadCommittedBlockIndisliveBlockDoBackfill,
                        ::testing::Values(false));

// Make sure backends wait for catalog version waits on the correct version and ignores the backend
// running the CREATE INDEX.
//
// Buggy behavior:
// 1. A: CREATE INDEX
// 1. B: other catver bumps
// 1. B: BEGIN
// 1. A: indislive
// 1. A: indisready
// 1. A: backfill get safe time (since this happens before the DELETE, the to-be-deleted row is
//       backfilled)
// 1. B: DELETE (since this happens with zero index permissions, no DELETE is sent to the index)
// 1. B: COMMIT
//
// Correct behavior:
// 1. A: CREATE INDEX
// 1. B: other catver bumps
// 1. B: BEGIN
// 1. A: indislive
// 1. B: DELETE
// 1. B: COMMIT
// 1. A: indisready
// 1. A: backfill get safe time
TEST_P(PgIndexBackfillReadCommittedBlockIndisliveBlockDoBackfill, CatVerBumps) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (i int PRIMARY KEY)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (1)", kTableName));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create index thread";
    auto create_idx_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    // We don't want the catalog version increments to conflict with the FOR UPDATE lock on the
    // catalog version row.
    ASSERT_OK(create_idx_conn.Execute("SET yb_user_ddls_preempt_auto_analyze=false"));
    ASSERT_OK(create_idx_conn.ExecuteFormat("CREATE INDEX $0 ON $1 (i)", kIndexName, kTableName));
    LOG(INFO) << "End create index thread";
  });

  ASSERT_OK(EnsureClientCreated());
  const std::string table_id = ASSERT_RESULT(GetTableIdByTableName(
      client_.get(), kDatabaseName, kTableName));
  std::shared_ptr<client::YBTableInfo> table_info = std::make_shared<client::YBTableInfo>();
  ASSERT_OK(LoggedWaitFor(
      [this]() {
        return client_->TableExists(client::YBTableName(
            YQL_DATABASE_PGSQL, kDatabaseName, kIndexName));
      },
      30s,
      "wait for index to exist"));

  // Need 2 catalog version bumps to make the following DML connection at a catalog version >= the
  // CREATE INDEX's local catalog version, at least until backfill happens.
  ASSERT_OK(BumpCatalogVersion(2, conn_.get()));
  // Ensure we get the new catalog version by resetting connection.  This also clears the cached
  // table schema version.
  conn_->Reset();
  ASSERT_OK(conn_->Execute("BEGIN"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  // If tservers have table schema version 3 but master has table schema version 2, that causes
  // schema version mismatch for DMLs.  Avoid that situation by not doing DMLs until the table
  // schema version stabilizes to 3.
  // 0 -> 1: add index to table
  // 1 -> 2: revert that because committing indislive fails on conflict with pg_yb_catalog_table
  // bumping catalog version when above BumpCatalogVersion also bumps it
  // 2 -> 3: add index to table (retry)
  ASSERT_OK(LoggedWaitFor(
      [this, table_info, &table_id]() -> Result<bool> {
        Synchronizer sync;
        RETURN_NOT_OK(client_->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
        RETURN_NOT_OK(sync.Wait());
        constexpr uint32_t kTargetVersion = 3;
        SCHECK_LE(table_info->schema.version(), kTargetVersion,
                  IllegalState,
                  "Unexpected schema version");
        return table_info->schema.version() == kTargetVersion;
      },
      60s,
      "wait for table to register index"));
  // Wait for index permission state changes to possibly go through (for the buggy case to fail).
  SleepFor(RegularBuildVsDebugVsSanitizers(5s, 30s, 60s));
  // It is unexpected for the index to be in backfill mode, let alone having committed indisready
  // permission.
  LOG_IF(WARNING,
         ASSERT_RESULT(IsAtTargetIndexStateFlags(kIndexName,
                                                 IndexStateFlags{IndexStateFlag::kIndIsLive,
                                                                 IndexStateFlag::kIndIsReady})))
      << "incorrectly advanced to indisready permission";
  ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0", kTableName));
  ASSERT_OK(conn_->Execute("COMMIT"));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  thread_holder_.JoinAll();

  const std::string query = Format("/*+IndexOnlyScan($0 $1)*/ SELECT count(*) FROM $0 WHERE i = 1",
                                   kTableName, kIndexName);
  ASSERT_OK(WaitForIndexScan(query));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(query)), 0);
}

class PgIndexBackfill1kRowsPerSec : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        Format("--backfill_index_write_batch_size=$0", kBackfillRateRowsPerSec));
    options->extra_tserver_flags.push_back(
        Format("--backfill_index_rate_rows_per_sec=$0", kBackfillRateRowsPerSec));
  }

 protected:
  static constexpr auto kBackfillRateRowsPerSec = 1000;
  static constexpr auto kNumRows = 10000;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfill1kRowsPerSec, ::testing::Bool());

// Test for GH Issue (#25250):
TEST_P(PgIndexBackfill1kRowsPerSec, ConcurrentDelete) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 (k int, v int, PRIMARY KEY (k ASC)) split at values "
      "(($1))", kTableName, kNumRows+1));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 (k, v) SELECT i, i FROM generate_series(1, $1) AS i;", kTableName, kNumRows));

  thread_holder_.AddThreadFunctor([this] {
    LOG(INFO) << "Begin create index thread";
    auto create_idx_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_idx_conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 (v) SPLIT INTO 10 TABLETS", kIndexName, kTableName));
    LOG(INFO) << "End create index thread";
  });

  ASSERT_OK(EnsureClientCreated());
  ASSERT_OK(WaitFor(
      [this]() {
        return client_->TableExists(client::YBTableName(
            YQL_DATABASE_PGSQL, kDatabaseName, kIndexName));
      },
      30s,
      "wait for index to exist"));
  ASSERT_OK(WaitForIndexProgressOutput(kPhase, kPhaseBackfilling));
  LOG(INFO) << "Index backfill has started";

  // Perform a DELETE half way into the backfill. This way the DELETE happens after a backfill
  // write time is chosen, but before the row 9999 is backfilled.
  SleepFor(MonoDelta::FromSeconds(kNumRows / (2 * kBackfillRateRowsPerSec)));
  ASSERT_OK(conn_->ExecuteFormat("DELETE FROM $0 WHERE k=$1", kTableName, kNumRows));
  LOG(INFO) << "Deleted row";

  // Ensure that we haven't yet finished backfilling the last row.
  const std::string& index_progress_query =
    "SELECT phase, tuples_done FROM pg_stat_progress_create_index";
  auto res = ASSERT_RESULT(conn_->Fetch(index_progress_query));
  ASSERT_EQ(ASSERT_RESULT(GetValue<std::string>(res.get(), 0, 0)), kPhaseBackfilling);
  auto tuples_backfilled = ASSERT_RESULT(GetValue<PGUint64>(res.get(), 0, 1));
  ASSERT_LT(tuples_backfilled, kNumRows);

  // Use an index only scan to ensure that the row with key kNumRows is absent in the index.
  // If the backfilled index entry for this key has a write time higher than the DELETE above,
  // the row would be present in the index and show up in an index only scan.
  const std::string query = Format("/*+IndexOnlyScan($0 $1) */ SELECT count(*) FROM $0 WHERE v=$2",
                                   kTableName, kIndexName, kNumRows);
  ASSERT_OK(WaitForIndexScan(query));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(query)), 0);
  thread_holder_.JoinAll();
}

class PgSerializeBackfillTest : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_default_transaction_isolation='serializable'");
  }
};

INSTANTIATE_TEST_CASE_P(, PgSerializeBackfillTest, ::testing::Bool());

TEST_P(PgSerializeBackfillTest, BackfillRead) {
  // TODO(#34412): A concurrent CREATE INDEX commits between backfill phases. Under
  // serializable isolation YBCCommitTransaction takes the transaction's first snapshot
  // after PreCommit_CheckForSerializationFailure has run, leaving an unprepared
  // SERIALIZABLEXACT that trips an assertion in ReleasePredicateLocks in debug builds.
  if (EnableTableLocks()) {
    GTEST_SKIP() << "Concurrent CREATE INDEX asserts under serializable isolation";
  }

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (i int)"));
  // Run backfill.
  ASSERT_OK(conn.Execute("CREATE INDEX ON t(i)"));
}

class PgIndexBackfillReadBeforeConcurrentUpdate : public PgIndexBackfillBlockDoBackfill {
 public:
  void SetUp() override {
    PgIndexBackfillBlockDoBackfill::SetUp();

    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0 (i int UNIQUE, j int)", kTableName));
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 (SELECT i, i FROM generate_series(1, 5) AS i)", kTableName));
  }

  void CreateIndexSimultaneously(
      const std::string& index_name, const std::string& index_definition) {
    thread_holder_.AddThreadFunctor([this, index_name, index_definition] {
      LOG(INFO) << "Begin create index " << index_name;
      PGConn index_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      ASSERT_OK(index_conn.Execute(index_definition));
      LOG(INFO) << "Done create index " << index_name;
    });
  }

  void CreateExpressionIndexSimultaneously(const std::string& index_name) {
    auto index_definition = Format(
        "CREATE INDEX $0 ON $1 ((j * j) ASC)", index_name, kTableName);
    CreateIndexSimultaneously(index_name, index_definition);
  }

  void CreatePartialIndexSimultaneously(const std::string& index_name) {
    auto index_definition = Format(
        "CREATE INDEX $0 ON $1 (j ASC) WHERE j > 2", index_name, kTableName);
    CreateIndexSimultaneously(index_name, index_definition);
  }
 protected:
  const CoarseDuration kThreadWaitTime = 60s;
  const IndexStateFlags index_state_flags =
      IndexStateFlags {IndexStateFlag::kIndIsLive, IndexStateFlag::kIndIsReady};
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillReadBeforeConcurrentUpdate, ::testing::Bool());

// Simulate the following:
//   Session A                                    Session B
//   ------------------------------------         -------------------------------------------
//   CREATE TABLE (i UNIQUE, j)
//   INSERT (i, i) for i in [1..5]
//
//   CREATE INDEX ( f(j) ) -- expr index
//   - indislive=true
//   - indisready=true
//   - backfill stage
//     - get safe time for read
//                                                UPDATE j = j + 100 WHERE i = 1
//                                                (DELETE (1, i=1) from index)
//                                                (INSERT (10201, i=1) to index)
//     - do the actual backfill
//       (insert (1, i=1) to index)
//   - indisvalid=true
TEST_P(PgIndexBackfillReadBeforeConcurrentUpdate, ExpressionIndex) {
  const std::string kExprIndex = "idx_expr_j";
  std::atomic<int> updates(0);

  // Initiate creation of the expression index that will block after acquiring backfill safe time.
  CreateExpressionIndexSimultaneously(kExprIndex);

  thread_holder_.AddThreadFunctor([this, &updates, &kExprIndex] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForIndexStateFlags(index_state_flags, kExprIndex));
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // DELETE (j=1) from the index
    // INSERT (j=10201) into the index
    LOG(INFO) << "running UPDATE on i = 1";
    ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = j + 100 WHERE i = 1", kTableName));
    updates++;
  });

  LOG(INFO) << "Unblock backfill...";
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));

  thread_holder_.WaitAndStop(kThreadWaitTime);
  ASSERT_EQ(updates.load(std::memory_order_acquire), 1);

  ASSERT_OK(CheckIndexConsistency(kExprIndex));
}

// A similar test to the ExpressionIndex above, but for partial indexes.
TEST_P(PgIndexBackfillReadBeforeConcurrentUpdate, PartialIndex) {
  const std::string kPartialIndex = "idx_partial_j";
  std::atomic<int> updates(0);
  int key = 2;

  // Initiate creation of the partial index that will block after acquiring backfill safe time.
  CreatePartialIndexSimultaneously(kPartialIndex);

  thread_holder_.AddThreadFunctor([this, &key, &updates, &kPartialIndex] {
    LOG(INFO) << "Begin write thread";
    ASSERT_OK(WaitForIndexStateFlags(index_state_flags, kPartialIndex));
    ASSERT_OK(WaitForBackfillSafeTime(kYBTableName));

    // Case 1: INSERT (j=102) into the index
    LOG(INFO) << "running UPDATE on i = " << key;
    ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = j + 100 WHERE i = $1", kTableName, key));
    key++;
    updates++;

    // Case 2: INSERT (j=103) into the index
    //         DELETE (j=3) from the index
    LOG(INFO) << "running UPDATE on i = " << key;
    ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = j + 100 WHERE i = $1", kTableName, key));
    key++;
    updates++;

    // Case 3: DELETE (j=4) from the index
    LOG(INFO) << "running UPDATE on i = " << key;
    ASSERT_OK(conn_->ExecuteFormat("UPDATE $0 SET j = j - 100 WHERE i = $1", kTableName, key));
    key++;
    updates++;
  });

  LOG(INFO) << "Unblock backfill...";
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));

  thread_holder_.WaitAndStop(kThreadWaitTime);
  ASSERT_EQ(updates.load(std::memory_order_acquire), 3);

  ASSERT_OK(CheckIndexConsistency(kPartialIndex));
}

class PgIndexBackfillIgnoreApplyTest : public PgIndexBackfillTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);

    options->extra_master_flags.push_back("--TEST_colocation_ids=1000,3000,2000");

    options->extra_tserver_flags.push_back("--TEST_transaction_ignore_applying_probability=1.0");
  }
};

TEST_P(PgIndexBackfillIgnoreApplyTest, Backward) {
  const std::string kDbName = "colodb";
  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 with COLOCATION = true", kDbName));
  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t2 (k INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (k INT, v INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (48)"));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (11, 99)"));
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_OK(conn.ExecuteFormat("CREATE UNIQUE INDEX idx ON test (v ASC)"));
}

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillIgnoreApplyTest, ::testing::Bool());

class PgIndexBackfillRpcStatsTest : public PgIndexBackfillTest {
 protected:
  Result<int64_t> GetBackfillReadRpcs() {
    return conn_->FetchRow<int64_t>(
        "SELECT COALESCE(sum(docdb_read_rpcs)::int8, 0) "
        "FROM pg_stat_statements(true) "
        "WHERE query LIKE 'BACKFILL%'");
  }

  Result<int64_t> GetCreateIndexReadRpcs() {
    return conn_->FetchRow<int64_t>(
        "SELECT COALESCE(sum(docdb_read_rpcs)::int8, 0) "
        "FROM pg_stat_statements(true) "
        "WHERE query LIKE 'CREATE INDEX%'");
  }

  Result<int64_t> BuildIndexAndGetRpcs(
      const std::string& create_index_sql, bool use_backfill_rpcs = true) {
    RETURN_NOT_OK(conn_->Fetch("SELECT pg_stat_statements_reset()"));
    RETURN_NOT_OK(conn_->Execute(create_index_sql));
    return use_backfill_rpcs ? GetBackfillReadRpcs() : GetCreateIndexReadRpcs();
  }

  // Verifies that RPCs are below max_enabled_rpcs when the optimization is enabled, and above
  // min_disabled_rpcs when it is disabled.
  Status ValidateRpcs(
      int64_t rpcs, bool optimization_enabled, int64_t max_enabled_rpcs,
      int64_t min_disabled_rpcs, const std::string& optimization_name) {
    if (rpcs == 0) {
      return STATUS(RuntimeError, "Expected some RPCs during backfill");
    }

    if (optimization_enabled && rpcs >= max_enabled_rpcs) {
      return STATUS_FORMAT(
          RuntimeError, "Expected < $0 RPCs with $1 enabled, got $2",
          max_enabled_rpcs, optimization_name, rpcs);
    }

    if (!optimization_enabled && rpcs <= min_disabled_rpcs) {
      return STATUS_FORMAT(
          RuntimeError, "Expected > $0 RPCs with $1 disabled, got $2",
          min_disabled_rpcs, optimization_name, rpcs);
    }

    return Status::OK();
  }
};

// Tests index backfill column projection optimization across various index types.
//
// The optimization reduces RPCs by fetching only columns needed for the index
// rather than entire rows. We validate this by creating tables with ~5KB rows but small
// indexed columns, then measuring RPCs with a 1KB fetch limit. With projection enabled,
// many rows fit per RPC; without it, each row requires its own RPC.
//
// Backfill workers run in separate backends, so GUCs must be set cluster-wide via
// ysql_pg_conf_csv to affect them. The test parameter controls whether projection is enabled.
class PgIndexBackfillColumnProjectionTest : public PgIndexBackfillRpcStatsTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillRpcStatsTest::UpdateMiniClusterOptions(options);
    const bool projection_enabled = GetParam();
    AppendCsvFlagValue(
        options->extra_tserver_flags, "ysql_pg_conf_csv",
        Format("yb_enable_pg_stat_statements_rpc_stats=true,"
               "yb_fetch_size_limit=$0,"
               "yb_enable_index_backfill_scan_optimization=$1",
               kFetchSizeLimit, projection_enabled ? "true" : "false"));
  }

  Status CreateWideTable(const std::string& table_name, const std::string& pk_def = "id") {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 ("
        "  id SERIAL,"
        "  col1 INT,"
        "  col2 TEXT,"
        "  col3 BOOLEAN,"
        "  padding TEXT,"
        "  PRIMARY KEY ($1)"
        ")", table_name, pk_def);
  }

  Status InsertTestData(const std::string& table_name, int num_rows = kNumRows) {
    return conn_->ExecuteFormat(
        "INSERT INTO $0 (col1, col2, col3, padding) "
        "SELECT i, 'text_' || i::text, (i % 2 = 0), repeat('x', $1) "
        "FROM generate_series(1, $2) AS i",
        table_name, kPaddingSize, num_rows);
  }

  Status ValidateRpcs(int64_t rpcs) {
    return PgIndexBackfillRpcStatsTest::ValidateRpcs(
        rpcs, GetParam(), kMaxProjectedRpcs, kMinUnprojectedRpcs, "column projection");
  }

  static constexpr int kFetchSizeLimit = 1000;
  static constexpr int kNumRows = 500;
  static constexpr int kPaddingSize = 5000;
  static constexpr int kMaxProjectedRpcs = 100;
  static constexpr int kMinUnprojectedRpcs = kNumRows / 4;
  static constexpr auto kTableName = "t";
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillColumnProjectionTest, ::testing::Bool());

// Single column HASH index
TEST_P(PgIndexBackfillColumnProjectionTest, SingleColumnHash) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs("CREATE INDEX idx ON t (col1 HASH)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Single column ASC index to verify storage strategy doesn't affect optimization
TEST_P(PgIndexBackfillColumnProjectionTest, SingleColumnAsc) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs("CREATE INDEX idx ON t (col1 ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Single column expression index - only col1 should be fetched
TEST_P(PgIndexBackfillColumnProjectionTest, SingleColumnExpression) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs("CREATE INDEX idx ON t (ABS(col1))"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Partial index where indexed column equals predicate column - col1 fetched only once
TEST_P(PgIndexBackfillColumnProjectionTest, SingleColumnPartialSameColumn) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t (col1) WHERE col1 > 100"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Partial index with different columns - both col1 and col2 must be fetched
TEST_P(PgIndexBackfillColumnProjectionTest, SingleColumnPartialDifferentColumn) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t (col1) WHERE col2 > 'text_100'"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Multi column index with HASH and ASC
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnHashAsc) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t (col1 HASH, col2 ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Multi column index with compound hash key
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnCompoundHash) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t ((col1, col2) HASH, col3 ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Multi column index where col2 appears in both compound hash and range - fetched only once
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnDuplicateColumn) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t ((col1, col2) HASH, col2 ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Index columns in different order than table definition (table: col1, col2, col3)
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnOutOfOrder) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t (col2 HASH, col1 ASC, col3 ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Index on (col1, col2) where PK is (col2, col3, col1) - tests column order independence
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnNonDefaultPkOrder) {
  ASSERT_OK(CreateWideTable(kTableName, "col2, col3, col1"));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs("CREATE INDEX idx ON t (col1, col2)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Multi column expression index - f(col1, col2) and g(col2), col2 fetched once
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnExpression) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t ((col1 + LENGTH(col2)) HASH, UPPER(col2) ASC)"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Multi column expression index with partial predicate using col2
TEST_P(PgIndexBackfillColumnProjectionTest, MultiColumnExpressionPartial) {
  ASSERT_OK(CreateWideTable(kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t ((col1 + LENGTH(col2)) HASH, UPPER(col2) ASC) "
      "WHERE col2 > 'text_100'"));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// The cases below check the row counts a build of a partial index reports.
class PgIndexBackfillPartialIndexTest : public PgIndexBackfillTest {
 protected:
  // The backfill of a concurrent build runs in a backend of its own, so the settings it reads have
  // to be set for the whole cluster.  The parameter is whether DocDB evaluates the predicate of the
  // index, which decides where the count of the base table has to come from.  The fixture this one
  // is built on also reads the parameter, for whether to take table locks.  Writing the count back
  // to pg_class is off by default, and the backend running the command is the one that writes it,
  // but it is set here too, so that what the cases depend on is in one place.
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    AppendCsvFlagValue(
        options->extra_tserver_flags, "ysql_pg_conf_csv",
        Format("yb_enable_update_reltuples_after_create_index=true,"
               "yb_fetch_size_limit=$0,"
               "yb_enable_index_backfill_scan_optimization=$1",
               kFetchSizeLimit, GetParam() ? "true" : "false"));
  }

  void CheckRowCounts(const std::string& index_name, int64_t base_rows, int64_t index_rows) {
    ASSERT_EQ(
        ASSERT_RESULT(conn_->FetchRow<float>(Format(
            "SELECT reltuples FROM pg_class WHERE relname = '$0'", kTableName))),
        base_rows);
    // The index count is the number of rows that were inserted into the index.
    ASSERT_EQ(
        ASSERT_RESULT(conn_->FetchRow<float>(Format(
            "SELECT reltuples FROM pg_class WHERE relname = '$0'", index_name))),
        index_rows);
  }

  // Creates the table the partial index cases build on.  The key is a range key and the predicate
  // of the index is on it, which is the shape where a predicate could be turned into a bind on the
  // key range the scan reads rather than a storage filter.  Rows outside such a bind would never be
  // scanned, so the base table count would lose them.
  //
  // The rows are narrow enough that a few of them fit under the fetch size limit, which is what
  // makes a response of the scan end by truncation: the row that does not fit is dropped from the
  // response and read again by the next request, so it is a row the storage layer reads twice.  A
  // row wider than the limit would instead end a response as soon as it is in it, and nothing would
  // ever be read twice.
  Status CreatePartialIndexTable(int num_tablets) {
    std::string split;
    for (int i = 1; i < num_tablets; ++i) {
      split += Format("$0($1)", split.empty() ? " SPLIT AT VALUES (" : ", ",
                      i * kNumRows / num_tablets);
    }
    if (!split.empty()) {
      split += ")";
    }
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0 (id INT, val INT, padding TEXT, PRIMARY KEY (id ASC))$1",
        kTableName, split));
    return conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i, repeat('x', $1) FROM generate_series(1, $2) AS i",
        kTableName, kNarrowPaddingSize, kNumRows);
  }

  Status CreatePartialIndex(PGConn* conn, const std::string& index_name, bool concurrent) {
    return conn->ExecuteFormat(
        "CREATE INDEX $0 $1 ON $2 (val) WHERE id > $3",
        concurrent ? "CONCURRENTLY" : "NONCONCURRENTLY", index_name, kTableName,
        kNumRows - kMatchingRows);
  }

  // The size of a response of a scan, which the size of a row is taken from, so that both of them
  // and the reason they go together stay in one place.
  static constexpr int kFetchSizeLimit = 1000;
  // A few of these rows fit in a response of that size.  See CreatePartialIndexTable.
  static constexpr int kNarrowPaddingSize = kFetchSizeLimit / 4;
  static constexpr int kNumRows = 500;
  static constexpr int64_t kMatchingRows = kNumRows / 2;
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillPartialIndexTest, ::testing::Bool());

// Check that
// - pg_stat_progress_create_index and the base table's pg_class.reltuples report the rows of the
//   base table
// - the index's pg_class.reltuples reports the rows that satisfy the predicate
//
// Both forms of index creation are covered because they obtain the count differently: the
// concurrent one reads it back from the master, which aggregates the counts reported by the
// backfill of each tablet, while the nonconcurrent one gets it from the scan running in this
// backend.
TEST_P(PgIndexBackfillPartialIndexTest, RowCounts) {
  ASSERT_OK(CreatePartialIndexTable(1 /* num_tablets */));

  for (const bool concurrent : {true, false}) {
    const std::string index_name = concurrent ? "idx_concurrent" : "idx_nonconcurrent";
    // Hold the build right after it is done backfilling so that the progress it reported can be
    // read while its row is still in the view.
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "postbackfill"));
    thread_holder_.AddThreadFunctor([this, concurrent, index_name] {
      auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      ASSERT_OK(CreatePartialIndex(&create_conn, index_name, concurrent));
    });
    ASSERT_OK((WaitForIndexProgressOutput(
        "datname, phase, command, tuples_done",
        std::make_tuple(kDatabaseName, kPhaseBackfilling,
                        concurrent ? kCommandConcurrently : kCommandNonconcurrently,
                        static_cast<int64_t>(kNumRows)))));
    ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
    thread_holder_.JoinAll();
    ASSERT_NO_FATALS(CheckRowCounts(index_name, kNumRows, kMatchingRows));
  }
}

// Check the row counts of a concurrent build at every level at which the rows it scanned are added
// up.  A batch is one statement to the backfill backend, a chunk is one backfill request from the
// master to a tablet server and gets through its rows in batches, and a tablet is backfilled in
// chunks.  The tablet server adds up what the batches of a chunk scanned, and the master adds up
// what the chunks of each tablet reported, each of them arriving with the key up to which that
// chunk backfilled.  Every one of those boundaries is a chance to count a row twice or to lose one,
// so give the build several tablets, several chunks per tablet, and several batches per chunk.  A
// chunk otherwise ends on a deadline.  TEST_backfill_paging_size ends it on a row count instead,
// but is only looked at between batches, so backfill_index_write_batch_size has to come down too.
TEST_P(PgIndexBackfillPartialIndexTest, RowCountsAggregation) {
  constexpr int kBatchRows = 7;
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "backfill_index_write_batch_size", Format("$0", kBatchRows)));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_backfill_paging_size", Format("$0", 5 * kBatchRows)));
  ASSERT_OK(CreatePartialIndexTable(3 /* num_tablets */));

  ASSERT_OK(CreatePartialIndex(conn_.get(), "idx_concurrent", true /* concurrent */));
  ASSERT_NO_FATALS(CheckRowCounts("idx_concurrent", kNumRows, kMatchingRows));
}

// Check the row counts of a concurrent build whose first chunk times out at the master.  The master
// sends that chunk again, so the tablet server redoes work it already did.  The count of a chunk
// travels to the master together with the key up to which that chunk backfilled, so a chunk that is
// redone must not be counted twice.  Bounding the rows of a chunk keeps the redone one short of the
// whole tablet, so that the resend resumes from a key rather than starting the tablet over.
TEST_P(PgIndexBackfillPartialIndexTest, RowCountsChunkRetry) {
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_backfill_paging_size", "50"));
  ASSERT_OK(CreatePartialIndexTable(1 /* num_tablets */));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_slowdown_backfill_by_ms", "3000"));
  const auto rpc_timeout = ASSERT_RESULT(
      cluster_->GetLeaderMaster()->GetFlag("ysql_index_backfill_rpc_timeout_ms"));
  ASSERT_OK(cluster_->SetFlagOnMasters("ysql_index_backfill_rpc_timeout_ms", "1000"));

  std::vector<ExternalDaemon*> tablet_servers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    tablet_servers.push_back(cluster_->tablet_server(i));
  }
  // The tablet server logs this when it is given the chunk that starts at the beginning of the
  // tablet, since the line it logs for a chunk carries the key that chunk starts from.  A build
  // sends that chunk once, so seeing the line a second time is the master having given up on that
  // chunk and sent it again, which is what this case is about.
  const auto kFirstChunkOfTablet = "from row \"\" for index"s;
  LogWaiter sent_waiter(tablet_servers, kFirstChunkOfTablet);
  thread_holder_.AddThreadFunctor([this] {
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(CreatePartialIndex(&create_conn, "idx_concurrent", true /* concurrent */));
  });
  ASSERT_OK(sent_waiter.WaitFor(60s * kTimeMultiplier));
  LogWaiter redone_waiter(tablet_servers, kFirstChunkOfTablet);
  ASSERT_OK(redone_waiter.WaitFor(60s * kTimeMultiplier));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_slowdown_backfill_by_ms", "0"));
  // An unslowed chunk can still take over 1s on slow builds, so it would never finish in time.
  ASSERT_OK(cluster_->SetFlagOnMasters("ysql_index_backfill_rpc_timeout_ms", rpc_timeout));
  thread_holder_.JoinAll();

  ASSERT_NO_FATALS(CheckRowCounts("idx_concurrent", kNumRows, kMatchingRows));
}

class PgIndexBackfillReadPointHistoryTest : public PgIndexBackfillColumnProjectionTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillColumnProjectionTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--backfill_index_write_batch_size=100");
    // A small batch size makes the index write batch flush in the middle of a backfill chunk.
    AppendCsvFlagValue(
        options->extra_tserver_flags, "ysql_pg_conf_csv", "ysql_session_max_batch_size=10");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillReadPointHistoryTest, ::testing::Values(true));

// Repro for GH #30372: multiple sequential BACKFILL chunks on the same backfill worker
// session reuse the same read_time_serial_no. The non-transactional index write batch has
// no read time, so the batcher picks Now() for the multi-tablet fan-out and that time gets
// saved to ReadPointHistory under the scan's serial no. The next chunk's scan then saves
// the older explicit backfill read time and fails
// DCHECK(read_time.read >= ipair.first->second.read_time().read).
//
// Also verifies that index backfill respects write batching at the pggate layer, i.e. that
// the number of write RPCs is not proportional to the number of rows (no flush per row).
TEST_P(PgIndexBackfillReadPointHistoryTest, SaveOlderReadTime) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 ("
      "  id SERIAL,"
      "  col1 INT,"
      "  col2 TEXT,"
      "  col3 BOOLEAN,"
      "  padding TEXT,"
      "  PRIMARY KEY (id)"
      ") SPLIT INTO 1 TABLETS", kTableName));
  ASSERT_OK(InsertTestData(kTableName));
  // The index must have multiple tablets: the fan-out of a non-transactional write batch
  // across tablets is what makes the batcher pick a read time for the index writes.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE INDEX idx ON $0 ((col1, col2) HASH, col3 ASC) SPLIT INTO 3 TABLETS", kTableName));

  // pg_stat_statements is per node and the backfill worker runs on the tserver hosting the
  // main table's tablet leader, so aggregate the stats across all tservers.
  int64_t write_rpcs = 0;
  int64_t write_ops = 0;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    auto conn = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(i)));
    const auto [rpcs, ops] = ASSERT_RESULT((conn.FetchRow<int64_t, int64_t>(
        "SELECT COALESCE(sum(docdb_write_rpcs)::int8, 0),"
        "       COALESCE(sum(docdb_write_operations)::int8, 0) "
        "FROM pg_stat_statements(true) "
        "WHERE query LIKE 'BACKFILL%'")));
    write_rpcs += rpcs;
    write_ops += ops;
  }
  ASSERT_EQ(write_ops, kNumRows);
  ASSERT_GT(write_rpcs, 1);
  ASSERT_LE(write_rpcs, kNumRows / 5);
}

// Multi column index on partitioned table
TEST_P(PgIndexBackfillColumnProjectionTest, PartitionedTable) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0 ("
      "  id SERIAL,"
      "  col1 INT,"
      "  col2 TEXT,"
      "  col3 BOOLEAN,"
      "  padding TEXT,"
      "  PRIMARY KEY (id, col1)"
      ") PARTITION BY RANGE (col1)", kTableName));

  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0_p1 PARTITION OF $0 FOR VALUES FROM (1) TO (251)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE $0_p2 PARTITION OF $0 FOR VALUES FROM (251) TO (501)", kTableName));

  ASSERT_OK(InsertTestData(kTableName));
  // Partitioned tables use non-concurrent index builds which don't issue BACKFILL queries.
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(
      "CREATE INDEX idx ON t (col1, col2)", /* use_backfill_rpcs */ false));
  ASSERT_OK(ValidateRpcs(rpcs));
}

// Tests to validate that pushing the index predicate down to the base table scan during backfill
// reduces the number of read RPCs.
class PgIndexBackfillPredicatePushdownTest : public PgIndexBackfillRpcStatsTest {
 protected:
  // Use a single tserver so that pg_stat_statements always captures backfill RPC stats on the same
  // node as the test connection.
  int GetNumTabletServers() const override { return 1; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillRpcStatsTest::UpdateMiniClusterOptions(options);
    const auto predicate_pushdown_enabled = GetParam() ? "true" : "false";
    options->replication_factor = 1;
    options->extra_tserver_flags.push_back(Format(
        "--ysql_pg_conf_csv=yb_enable_pg_stat_statements_rpc_stats=true,"
        "yb_fetch_row_limit=$0,"
        "yb_enable_index_backfill_scan_optimization=$1",
        kFetchRowLimit, predicate_pushdown_enabled));
  }

  void SetUp() override {
    PgIndexBackfillRpcStatsTest::SetUp();
    ASSERT_OK(CreateTable(kTableName));
    ASSERT_OK(InsertTestData(kTableName));
  }

  Status CreateTable(const std::string& table_name) {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 ("
        "  id SERIAL,"
        "  col1 INT,"
        "  col2 TEXT,"
        "  PRIMARY KEY (id)"
        ") SPLIT INTO 1 TABLETS",
        table_name);
  }

  Status InsertTestData(const std::string& table_name) {
    return conn_->ExecuteFormat(
        "INSERT INTO $0 (col1, col2) (SELECT i, 'text_' || i FROM generate_series(1, $1) AS i)",
        table_name, kNumRows);
  }

  Status ValidateRpcs(int64_t rpcs) {
    return PgIndexBackfillRpcStatsTest::ValidateRpcs(
        rpcs, GetParam(), kMaxPushdownRpcs, kMinNoPushdownRpcs, "predicate pushdown");
  }

  // Predicate col1 > 400 matches rows 401-500 (100 rows).
  // With kFetchRowLimit=10, each RPC returns exactly 10 rows:
  //  - Pushdown enabled:  100 matching rows / 10 = 10 RPCs
  //  - Pushdown disabled: 500 total rows    / 10 = 50 RPCs
  static constexpr int kFetchRowLimit = 10;
  static constexpr int kNumRows = 500;
  static constexpr int kMaxPushdownRpcs = 10 + 1;
  static constexpr int kMinNoPushdownRpcs = 50 - 1;
  static constexpr int kExactNoPushdownRpcs = kNumRows / kFetchRowLimit;
  static constexpr auto kTableName = "test_predicate_pushdown";
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillPredicatePushdownTest, ::testing::Bool());

// Partial hash index: predicate column is the same as the indexed column.
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialHashSameColumn) {
  auto rpcs = ASSERT_RESULT(
      BuildIndexAndGetRpcs(Format(
          "CREATE INDEX idx ON $0 (col1 HASH) SPLIT INTO 1 TABLETS WHERE col1 > 400", kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx"));
}

// Partial range index: predicate column is the same as the indexed column.
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialRangeSameColumn) {
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx ON $0 (col1 ASC) WHERE col1 > 400", kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx"));
}

// Partial index where the predicate column differs from the indexed column.
// The index is on col2, but the predicate filters on col1 (20% selectivity).
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialIndexDifferentPredicateColumn) {
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx ON $0 (col2 ASC) WHERE col1 > 400", kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx"));
}

// Partial index whose predicate contains a zero-argument volatile function.
// Postgres optimizes the predicate to a one-time evaluation since the function contains no column
// references. This one-time evaluation is inlined, and therefore the CREATE INDEX command allows
// this predicate even though it is marked as volatile.
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialIndexVolatilePredicateZeroArg) {
  ASSERT_OK(conn_->Execute(
      "CREATE FUNCTION volatile_const() RETURNS INT VOLATILE "
      "AS $$ SELECT 400 $$ LANGUAGE SQL"));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx ON $0 (col1 ASC) WHERE col1 > volatile_const()", kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx"));
}

// Partial index whose predicate contains a volatile function with a column argument.
// The presence of the column arguments forces this function to be evaluated per-row.
// Postgres executes the function as an inlined expression, and therefore the CREATE INDEX command
// allows this predicate even though it is marked as volatile.
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialIndexVolatilePredicate) {
  ASSERT_OK(conn_->Execute(
      "CREATE FUNCTION identity_volatile(x INT) RETURNS INT VOLATILE "
      "AS $$ SELECT x $$ LANGUAGE SQL"));
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx ON $0 (col1 ASC) WHERE identity_volatile(col1) > 400", kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx"));
}

// Partial index whose predicate invokes an immutable variadic function. Execution of variadic
// functions are not supported for expression pushdown, nor can it be inlined. This test validates
// that the predicate pushdown optimization is not applied to this case.
TEST_P(PgIndexBackfillPredicatePushdownTest, PartialIndexVariadicPredicate) {
  ASSERT_OK(conn_->Execute(
      "CREATE FUNCTION identity_variadic(VARIADIC args INT[]) RETURNS INT IMMUTABLE "
      "AS $$ SELECT args[1] $$ LANGUAGE SQL"));

  // Index 1: predicate is an unpushable variadic function call.
  auto rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx1 ON $0 (col1 ASC) WHERE identity_variadic(VARIADIC ARRAY[col1]) > 400",
      kTableName)));
  ASSERT_EQ(rpcs, kExactNoPushdownRpcs);
  ASSERT_OK(CheckIndexConsistency("idx1"));

  // Index 2: predicate is <unpushable OR pushable>. The unpushable sub-expression makes the entire
  // OR expression unpushable, so the predicate pushdown optimization is not applied.
  rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx2 ON $0 (col1 ASC) "
      "WHERE identity_variadic(VARIADIC ARRAY[col1]) > 400 OR col1 > 450",
      kTableName)));
  ASSERT_EQ(rpcs, kExactNoPushdownRpcs);
  ASSERT_OK(CheckIndexConsistency("idx2"));

  // Index 3: predicate is <pushable AND unpushable>. Unlike OR, the optimizer can extract the
  // pushable sub-expression from an AND clause and push only that part to DocDB. So col1 > 400 is
  // pushed, filtering to 100 rows before the local check.
  rpcs = ASSERT_RESULT(BuildIndexAndGetRpcs(Format(
      "CREATE INDEX idx3 ON $0 (col1 ASC) "
      "WHERE col1 > 400 AND identity_variadic(VARIADIC ARRAY[col1]) > 400",
      kTableName)));
  ASSERT_OK(ValidateRpcs(rpcs));
  ASSERT_OK(CheckIndexConsistency("idx3"));
}

// Test to validate concurrent updates to non-key columns of a covering index during index backfill.
TEST_P(PgIndexBackfillBlockDoBackfill, ConcurrentInplaceUpdateCoveringIndex) {
  constexpr int kNumRows = 10;
  const auto update_query = "UPDATE tbl SET v1 = v1 + 1000, v2 = v2 + 1000 WHERE k = $0";

  ASSERT_OK(conn_->Execute("CREATE TABLE tbl (k int PRIMARY KEY, v1 int, v2 int)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO tbl SELECT i, i, i * 10 FROM generate_series(1, $0) AS i", kNumRows));

  // Create a covering index in the background and block before backfill.
  thread_holder_.AddThreadFunctor([this] {
    auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(conn.Execute(
        "CREATE INDEX idx_tbl ON tbl (k ASC) INCLUDE (v1, v2)"));
  });

  // Wait for safe time to be picked.
  const client::YBTableName yb_table(YQL_DATABASE_PGSQL, kDatabaseName, "tbl");
  ASSERT_OK(WaitForBackfillSafeTime(yb_table));

  // Update the remaining rows in the index. Some rows may have already been backfilled.
  thread_holder_.AddThreadFunctor([this, update_query] {
    auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    for (int i = 1; i <= kNumRows; ++i) {
      ASSERT_OK(conn.ExecuteFormat(update_query, i));
    }

    // Unblock CREATE INDEX to validate the index.
    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  });

  thread_holder_.JoinAll();
  ASSERT_OK(WaitForIndexScan("/*+IndexOnlyScan(tbl idx_tbl)*/ SELECT v1, v2 FROM tbl"));

  // Validate that the index is consistent.
  ASSERT_OK(CheckIndexConsistency("idx_tbl"));
}

// Test class for verifying that killing the PG backend running CREATE INDEX CONCURRENTLY
// propagates the cancellation to the master-side backfill.
//
// Reproduces the bug where pg_terminate_backend kills only the PG connection but leaves
// the distributed backfill on the master running indefinitely.
//
// Parameterized via PgIndexBackfillTest::EnableTableLocks() (::testing::Bool()):
//   false -- legacy mode: DDL uses an autonomous kDDL transaction
//            (use_regular_transaction_block=false)
//   true  -- transactional DDL mode: DDL participates in the kPlain session transaction
//            (use_regular_transaction_block=true, ysql_yb_ddl_transaction_block_enabled=true)
// Both paths must be tested because GetDdlTransactionMetadata fetches metadata from different
// transactions depending on the mode.
class PgIndexBackfillCancellationTest : public PgIndexBackfillTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillTest::UpdateMiniClusterOptions(options);
    // This test uses SPLIT INTO 1 TABLETS and only needs one tserver.  Use RF=1 so the
    // system.transactions table (and all other system tables) can be created with a single
    // tserver.  Also cap ysql_num_tablets=1 so user table initialization stays minimal.
    options->replication_factor = 1;
    options->extra_tserver_flags.push_back("--ysql_num_tablets=1");
    // Slow down each BackfillIndex RPC so we have time to kill the backend mid-backfill
    // and then observe whether additional chunks continue to be issued.
    options->extra_tserver_flags.push_back(
        Format("--TEST_slowdown_backfill_by_ms=$0", kSlowdown.ToMilliseconds()));
    // Limit rows scanned per BackfillIndex RPC so the master must issue multiple sequential
    // RPCs per tablet (resume chunks).  Without this, all kNumRows fit in a single RPC and
    // the kill always arrives after backfill is already done, leaving nothing to observe.
    //
    // Two flags together produce kNumRows/kFetchRowLimit sequential BackfillIndex RPCs
    // (kFetchRowLimit rows each):
    // - yb_fetch_row_limit=kFetchRowLimit: controls how many rows PostgreSQL fetches from
    //   DocDB per BACKFILL INDEX SQL call.
    options->extra_tserver_flags.push_back(
        Format("--ysql_yb_fetch_row_limit=$0", kFetchRowLimit));
    options->extra_tserver_flags.push_back(
        Format("--TEST_backfill_paging_size=$0", kFetchRowLimit));
    options->extra_master_flags.push_back(
        Format("--ddl_requester_liveness_check_interval_secs=$0",
               kLivenessInterval.ToSeconds()));
    options->extra_master_flags.push_back(
        Format("--transaction_rpc_timeout_ms=$0",
               kTransactionRpcTimeout.ToMilliseconds()));
    options->extra_tserver_flags.push_back(
        Format("--transaction_heartbeat_usec=$0",
               kTransactionHeartbeat.ToMicroseconds()));
    options->extra_tserver_flags.push_back(
        Format("--pg_client_session_expiration_ms=$0",
               kPgClientSessionExpiration.ToMilliseconds()));
    options->extra_tserver_flags.push_back(
        Format("--pg_client_heartbeat_interval_ms=$0",
               kPgClientHeartbeatInterval.ToMilliseconds()));
  }

  int GetNumTabletServers() const override { return 1; }

 protected:
  Status SetupAndKillBackend() {
    // Sanity check to make sure that we have enough rows for the test.
    // Roughly it verifies that the time needed to abort the backfill is less
    // than the time to finish the full backfill.
    const MonoDelta abort_detection_window =
        kPgClientSessionExpiration + kLivenessInterval + kTransactionRpcTimeout
        + kTransactionHeartbeat + kWaitForMaxDelay;
    const MonoDelta min_remaining_backfill_time =
        kSlowdown * (kExpectedTotalBackfillRpcs - 1);

    // Added 2x factor as safety margin
    SCHECK_GT(min_remaining_backfill_time, abort_detection_window * 2, IllegalState,
              "kNumRows too small, the backfill could finish before "
              "the master detects the killed backend.");

    RETURN_NOT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0 (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS", kTableName));
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) AS i",
        kTableName, kNumRows));

    CountDownLatch pid_ready(1);
    thread_holder_.AddThreadFunctor([this, &pid_ready] {
      auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
      create_index_pid_.store(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()")));
      pid_ready.CountDown();
      auto s = conn.ExecuteFormat(
          "CREATE INDEX CONCURRENTLY $0 ON $1 (v)", kIndexName, kTableName);
      create_index_completed_ok_.store(s.ok());
      LOG(INFO) << "CREATE INDEX returned: " << s;
    });

    pid_ready.Wait();

    // No artificial timeout here, count on the gtest-level timeout
    RETURN_NOT_OK(WaitFor(
        [this]() -> Result<bool> {
          return VERIFY_RESULT(TotalBackfillRpcCalls(cluster_.get())) >= 1;
        },
        MonoDelta::kMax, "first BackfillIndex RPC to complete",
        1ms, 1.1, kWaitForMaxDelay));

    SCHECK_EQ(VERIFY_RESULT(BackfillAbortedCount(cluster_.get())), 0, IllegalState,
              "backfill_aborted counter must be 0 before the kill");

    auto terminated = VERIFY_RESULT(conn_->FetchRow<bool>(
        Format("SELECT pg_terminate_backend($0)", create_index_pid_.load())));
    if (!terminated) {
      return STATUS(IllegalState, "pg_terminate_backend returned false");
    }
    LOG(INFO) << "Terminated CREATE INDEX backend PID " << create_index_pid_.load();
    return Status::OK();
  }

  // gflag values pinned here.
  const MonoDelta kSlowdown = 1s;
  const MonoDelta kTransactionRpcTimeout = 1s * kTimeMultiplier;
  const MonoDelta kTransactionHeartbeat = 500ms;
  const MonoDelta kLivenessInterval = 1s;
  // pg_client_heartbeat_interval_ms validator requires strictly > 1000ms.
  const MonoDelta kPgClientHeartbeatInterval = 1100ms;
  const MonoDelta kPgClientSessionExpiration = 3s;

  // WaitFor poll cap used to observe the abort counter in the positive test.
  const MonoDelta kWaitForMaxDelay = 100ms;

  // ceil(kNumRows / kFetchRowLimit)
  static constexpr int kFetchRowLimit = 500;
  static constexpr int kNumRows = 12000;
  static constexpr int kExpectedTotalBackfillRpcs =
      (kNumRows + kFetchRowLimit - 1) / kFetchRowLimit;

  // Populated by the CREATE INDEX CONCURRENTLY thread.
  std::atomic<int32_t> create_index_pid_{0};
  std::atomic<bool> create_index_completed_ok_{false};
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillCancellationTest, ::testing::Bool());

// Regression test: after pg_terminate_backend kills the CREATE INDEX CONCURRENTLY session,
// the master must stop issuing new BackfillIndex RPCs to tservers.
//
// Without the liveness check: the master continues launching backfill chunks, visible as new
// BackfillIndex RPC completions on tservers after the backend is gone.
// With the liveness check: the master detects the DDL transaction is ABORTED and stops.
TEST_P(PgIndexBackfillCancellationTest, BackfillStopsAfterBackendKill) {
  ASSERT_OK(SetupAndKillBackend());

  // Wait for the master to observe the aborted transaction after
  // BackfillTable::Abort, which bumps backfill_aborted
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        return VERIFY_RESULT(BackfillAbortedCount(cluster_.get())) == 1;
      },
      20s * kTimeMultiplier, "backfill_aborted counter to reach 1",
      1ms, 1.1, kWaitForMaxDelay));

  // At most one chunk can still be in flight
  auto rpcs = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  EXPECT_LT(rpcs + 1, kExpectedTotalBackfillRpcs)
      << "Abort fired but already issued " << rpcs << " of "
      << kExpectedTotalBackfillRpcs << " expected BackfillIndex RPCs";

  // Maybe an overkill, we already know that Abort() was called.
  //
  // As an additional insurance wait for sometime (enough for ~2 RPCs),
  // and check again. The new count must be less than rpcs + 1,
  // +1 is in case one RPC was in-flight at the time of the kill.
  SleepFor(kSlowdown * kTimeMultiplier * 3);
  auto rpcs_after = ASSERT_RESULT(TotalBackfillRpcCalls(cluster_.get()));
  EXPECT_LE(rpcs_after, rpcs + 1)
      << "BackfillIndex RPC count grew after abort fired, expected: "
      << rpcs_after << " <= " << rpcs + 1;

  thread_holder_.JoinAll();
  EXPECT_FALSE(create_index_completed_ok_.load())
      << "CREATE INDEX completed before pg_terminate_backend interrupted it";
}

TEST_P(
    PgIndexBackfillCancellationTest,
    YB_DISABLE_TEST_IN_TSAN(MasterDoesntBatchYsqlBackfillRequests)) {
  auto* ts1 = cluster_->tablet_server(0);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn_admin = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT, v1 INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT i,i,i from generate_series(1, 100) as i"));

  // Block CREATE INDEX at the backfill phase.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));

  auto conn1_pid = ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  LogWaiter log_waiter1(ts1, "blocking concurrent index backfill");
  auto create_index_future = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("CREATE INDEX test_v ON test(v)");
  });
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  // Kill the backend while it is blocked at the backfill phase.
  LOG(INFO) << "Killing backend pid " << conn1_pid;
  ASSERT_EQ(
      ASSERT_RESULT(
          conn_admin.FetchRowAsString(yb::Format("SELECT pg_terminate_backend($0)", conn1_pid))),
      "1");
  ASSERT_NOK(create_index_future.get());

  // Unblock the phase so it doesn't affect subsequent CREATE INDEX statements.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));

  if (EnableTableLocks()) {
    // Wait for session expiry so that the locks are released.
    SleepFor(kPgClientSessionExpiration * kTimeMultiplier * 2);
  }

  LogWaiter log_waiter2(
      cluster_->GetLeaderMaster(), "Will be only backfilling one index at a time");
  // A subsequent create index should succeed and its backfill shouldn't be batched.
  ASSERT_OK(conn2.Execute("CREATE INDEX test_v1 ON test(v1)"));
  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  // Verify the index is consistent using the built-in consistency checker.
  ASSERT_RESULT(conn2.Fetch("SELECT yb_index_check('test_v1'::regclass)"));

  // Verify the index is actually usable.
  auto values = ASSERT_RESULT(conn2.FetchRows<std::string>(
      "EXPLAIN SELECT * FROM test WHERE v1 = 1"));
  bool found_index_scan = false;
  for (const auto& value : values) {
    if (value.find("Index") != std::string::npos && value.find("test_v1") != std::string::npos) {
      found_index_scan = true;
      break;
    }
  }
  ASSERT_TRUE(found_index_scan) << "Expected index scan using test_v1 in EXPLAIN output";
}

// Checks that when a CREATE INDEX picks up an index left behind by a killed CREATE INDEX, the
// left-behind index is backfilled with the killed statement's origination time and the new index
// with the new statement's.
TEST_P(PgIndexBackfillCancellationTest,
    YB_DISABLE_TEST_IN_TSAN(BackfillAfterLeftoverIndexCarriesOrigination)) {
  auto* tserver = cluster_->tablet_server(0);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*tserver));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*tserver));
  auto conn_admin = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*tserver));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT, v1 INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT i,i,i from generate_series(1, 100) as i"));

  // Leave an index behind: start a CREATE INDEX with its origination time pinned, hold it just
  // before its backfill, then kill its backend.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  auto conn1_pid = ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  ASSERT_OK(PinOriginationTime(conn1, kPinnedOriginationTime));
  LogWaiter blocked_before_backfill_waiter(tserver, "blocking concurrent index backfill");
  // Declared before the guard, so that the guard unblocks CREATE INDEX before the future's
  // destructor waits for it.
  std::future<Status> create_test_v_future;
  auto phase_unblocker_guard = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"),
        "unblock CREATE INDEX");
  });
  create_test_v_future = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("CREATE INDEX test_v ON test(v)");
  });
  ASSERT_OK(blocked_before_backfill_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
  ASSERT_EQ(
      ASSERT_RESULT(
          conn_admin.FetchRowAsString(yb::Format("SELECT pg_terminate_backend($0)", conn1_pid))),
      "1");
  ASSERT_NOK(create_test_v_future.get());
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  if (EnableTableLocks()) {
    // Wait for session expiry so that the locks are released.
    SleepFor(kPgClientSessionExpiration * kTimeMultiplier * 2);
  }

  // Run a second CREATE INDEX, pinned to a different time.  Its BackfillIndex request moves both
  // test_v and test_v1 to DO_BACKFILL.
  ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet=1"));
  BackfillOriginationCollector collector(cluster_->tserver_daemons());
  ASSERT_OK(PinOriginationTime(conn2, kSecondPinnedOriginationTime));
  ASSERT_OK(conn2.Execute("CREATE INDEX test_v1 ON test(v1)"));

  ASSERT_OK(CheckBackfillOriginations(
      collector, {{"test_v", kPinnedOriginationTime}, {"test_v1", kSecondPinnedOriginationTime}}));
}

// Checks that when one BackfillIndex request moves the indexes of two overlapping CREATE INDEX
// statements on one table to DO_BACKFILL, each index is backfilled with its own statement's
// origination time.
TEST_P(PgIndexBackfillTest, OverlappingCreateIndexesCarryOwnOrigination) {
  if (EnableTableLocks()) {
    GTEST_SKIP() << "Object locking serializes CREATE INDEX statements on one table";
  }
  auto* tserver_a = cluster_->tablet_server(0);
  auto* tserver_b = cluster_->tablet_server(1);
  // On different TServers, so that the two statements' local Postgres locks on the table do not
  // conflict.
  auto conn_a = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*tserver_a));
  auto conn_b = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*tserver_b));

  ASSERT_OK(conn_a.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT, v1 INT)"));
  ASSERT_OK(conn_a.Execute("INSERT INTO test SELECT i, i, i FROM generate_series(1, 100) AS i"));

  // Start a CREATE INDEX on each connection, pinned to different times, and hold both just before
  // their BackfillIndex requests, with their indexes ready.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  ASSERT_OK(PinOriginationTime(conn_a, kPinnedOriginationTime));
  ASSERT_OK(PinOriginationTime(conn_b, kSecondPinnedOriginationTime));
  // After each catalog version bump B's CREATE INDEX makes, it would otherwise wait for every
  // backend, including A's, to reach that version, and A's backend cannot while A's CREATE INDEX
  // is held.
  ASSERT_OK(conn_b.Execute("SET yb_disable_wait_for_backends_catalog_version = true"));
  LogWaiter a_blocked_waiter(tserver_a, "blocking concurrent index backfill");
  LogWaiter b_blocked_waiter(tserver_b, "blocking concurrent index backfill");
  // Declared before the guard, so that the guard unblocks CREATE INDEX before the futures'
  // destructors wait for it.
  std::future<Status> create_a_future, create_b_future;
  auto phase_unblocker_guard = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"),
        "unblock CREATE INDEX");
  });
  create_a_future = std::async(std::launch::async, [&]() -> Status {
    return conn_a.Execute("CREATE INDEX test_v ON test(v)");
  });
  ASSERT_OK(a_blocked_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
  create_b_future = std::async(std::launch::async, [&]() -> Status {
    return conn_b.Execute("CREATE INDEX test_v1 ON test(v1)");
  });
  ASSERT_OK(b_blocked_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  // Release both statements' BackfillIndex requests, and check that each index is backfilled with
  // its own statement's origination time.  The first request to reach master moves both indexes to
  // DO_BACKFILL.
  ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet=1"));
  BackfillOriginationCollector collector(cluster_->tserver_daemons());
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  ASSERT_OK(CheckBackfillOriginations(
      collector, {{"test_v", kPinnedOriginationTime}, {"test_v1", kSecondPinnedOriginationTime}}));
}

// Negative-regression test: demonstrates the pre-fix bug.
//
// With --TEST_skip_ddl_requester_liveness_check=true the master never starts the
// liveness task, so it never detects the ABORTED transaction and keeps issuing
// BackfillIndex RPCs until every chunk has completed.  The test waits until the total
// RPC count reaches kExpectedTotalBackfillRpcs.
class PgIndexBackfillCancellationWithoutFixTest : public PgIndexBackfillCancellationTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgIndexBackfillCancellationTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--TEST_skip_ddl_requester_liveness_check=true");
  }
};

INSTANTIATE_TEST_CASE_P(, PgIndexBackfillCancellationWithoutFixTest, ::testing::Values(false));

TEST_P(PgIndexBackfillCancellationWithoutFixTest, BackfillContinuesAfterBackendKill) {
  ASSERT_OK(SetupAndKillBackend());

  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        return VERIFY_RESULT(TotalBackfillRpcCalls(cluster_.get())) >=
               kExpectedTotalBackfillRpcs;
      },
      MonoDelta::kMax, "all BackfillIndex RPCs to complete"));

  // With the liveness check disabled, BackfillTable::Abort must never be called.
  EXPECT_EQ(ASSERT_RESULT(BackfillAbortedCount(cluster_.get())), 0)
      << "backfill_aborted fired despite --TEST_skip_ddl_requester_liveness_check=true";

  thread_holder_.JoinAll();
  EXPECT_FALSE(create_index_completed_ok_.load())
      << "CREATE INDEX completed before pg_terminate_backend interrupted it";
}

namespace {

// Running DDLs concurrently with the concurrent-DDL feature disabled requires failing catalog
// writes on catalog version mismatch; auto analyze is off so its DDLs don't trip that flag.
void DisableConcurrentDDL(ExternalMiniClusterOptions* opts) {
  // Disable table locks so the ALTER can land mid-backfill instead of queueing behind it.
  ToggleDDLMode(opts->extra_tserver_flags, /* use_legacy = */ true);
  ToggleDDLMode(opts->extra_master_flags, /* use_legacy = */ true);
  opts->extra_tserver_flags.emplace_back(
      "--yb_fail_catalog_write_on_catalog_version_mismatch=true");
  opts->extra_tserver_flags.emplace_back("--ysql_enable_auto_analyze=false");
}

// Backfill at 10 rows/sec. Callers must also set yb_fetch_row_limit = 1 on the database: the
// write batch size alone does not bound a BACKFILL statement's read page.
void ThrottleIndexBackfill(ExternalMiniClusterOptions* opts) {
  opts->extra_tserver_flags.emplace_back("--backfill_index_write_batch_size=1");
  opts->extra_tserver_flags.emplace_back("--backfill_index_rate_rows_per_sec=10");
}

}  // namespace

class PgSchemaVersionMismatchBackfillTest : public LibPqTestBase {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    LibPqTestBase::UpdateMiniClusterOptions(opts);
    DisableConcurrentDDL(opts);
    ThrottleIndexBackfill(opts);
    // No retries: a retried chunk's fresh backfill connection would succeed and hide the error.
    opts->extra_master_flags.emplace_back("--index_backfill_rpc_max_retries=0");
  }
};

// A mismatch hit by BACKFILL INDEX must reach the CREATE INDEX client as 40001, not XX000.
TEST_F(PgSchemaVersionMismatchBackfillTest, BackfillSurfacesAsSerializationFailure) {
  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v1 INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 100) i"));
  // One row per BACKFILL statement, so 100 rows keep statements pending on the cached backfill
  // connection for ~10 s. A database setting applies after catalog preload, so backend startup
  // still fetches catalogs in full pages.
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE $0 SET yb_fetch_row_limit = 1", kDatabaseName));

  // Connect to every tserver before CREATE INDEX: a node's first connection waits for relcache
  // init, which would otherwise delay the poll below and eat the backfill's throttle budget.
  std::vector<PGConn> ts_conns;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ts_conns.push_back(ASSERT_RESULT(
        ConnectToTsForDB(*cluster_->tablet_server(i), kDatabaseName)));
  }

  Status create_index_status;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn, &create_index_status] {
    create_index_status = conn.Execute("CREATE INDEX idx ON t (v1)");
  });

  // The backfill connection lands on the tablet leader's node, so poll every tserver. Each chunk's
  // statement embeds a distinct row range: a text change proves the connection has cached the
  // table and is still mid-backfill.
  std::string first_seen_query;
  ASSERT_OK(WaitFor([&ts_conns, &first_seen_query]() -> Result<bool> {
    for (auto& ts_conn : ts_conns) {
      auto queries = VERIFY_RESULT(ts_conn.FetchRows<std::string>(
          "SELECT query FROM pg_stat_activity WHERE query LIKE 'BACKFILL INDEX%'"));
      for (const auto& query : queries) {
        if (first_seen_query.empty()) {
          first_seen_query = query;
        } else if (query != first_seen_query) {
          return true;
        }
      }
    }
    return false;
  }, MonoDelta::FromSeconds(60 * kTimeMultiplier), "backfill completed a chunk"));

  // Another node, so PG-level locks don't queue the ALTER behind CREATE INDEX.
  auto ddl_conn = ASSERT_RESULT(ConnectToTsForDB(*cluster_->tablet_server(1), kDatabaseName));
  // Fail the DDL after the DocDB schema change: the rollback leaves the schema version bumped with
  // no catalog version bump, so the backfill connection never invalidates its now-stale cache.
  ASSERT_OK(ddl_conn.Execute("SET yb_test_fail_next_ddl = 1"));
  ASSERT_NOK(ddl_conn.Execute("ALTER TABLE t ADD COLUMN v2 INT"));

  thread_holder.JoinAll();
  // The backfill may win the race and succeed; a failure must be retryable, never XX000.
  if (create_index_status.ok()) {
    return;
  }
  LOG(INFO) << "Client-visible error: " << create_index_status;
  const auto pg_error = PgsqlError::ValueFromStatus(create_index_status);
  ASSERT_TRUE(pg_error.has_value()) << create_index_status;
  ASSERT_EQ(*pg_error, YBPgErrorCode::YB_PG_T_R_SERIALIZATION_FAILURE) << create_index_status;
}

class PgIndexBackfillRPCWorkersUsageTest : public PgMiniTestBase {
  static constexpr auto kIndexPrefix = "idx_with_long_prefix_";

 protected:
  void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    PgMiniTestBase::OverrideMiniClusterOptions(options);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_workers_limit) = 32;
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_disable_wait_for_backends_catalog_version) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_disable_index_backfill) = false;
  }

  size_t NumTabletServers() override {
    return 1;
  }

  void RunTest() {
    constexpr auto kFreeWorkers = 4;
    constexpr auto kNumBackfills = kFreeWorkers + 2;
    auto conn = ASSERT_RESULT(Connect());
    for (auto idx : std::views::iota(0, kNumBackfills)) {
      ASSERT_OK(conn.ExecuteFormat(
          "CREATE TABLE t_$0 (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS", idx));
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO t_$0 VALUES(1, 1)", idx));
    }
    ASSERT_OK(RunProbeQuery(conn));
    TestThreadHolder thread_holder;
    const auto rpc_blockers_count = make_unsigned(FLAGS_rpc_workers_limit);
    std::counting_semaphore<0xFFFF> free_blockers{rpc_blockers_count};
    CountDownLatch rpc_blockers{rpc_blockers_count}, rpc_block{1}, rpc_short_block{1};
    const auto cleanup = ScopeExit([&rpc_block, rpc_blockers_count, &free_blockers] {
      rpc_block.CountDown();
      for ([[maybe_unused]] auto _ : std::views::iota(0U, rpc_blockers_count)) {
        free_blockers.acquire();
      }
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
    });
    auto backfill_phase_unblocker = std::optional(ScopeExit([this] {
      ASSERT_OK(UpdateIndexBlockPhase(std::nullopt));
    }));
    ASSERT_OK(UpdateIndexBlockPhase("backfill"));
    for (auto idx : std::views::iota(0, kNumBackfills)) {
      thread_holder.AddThread([this, idx] {
        auto conn = ASSERT_RESULT(Connect());
        ASSERT_OK(conn.ExecuteFormat(
            "CREATE UNIQUE INDEX $0$1 ON t_$1(v) SPLIT INTO 1 TABLETS", kIndexPrefix, idx));
      });
    }

    ASSERT_OK(WaitFor(
        [&conn]() -> Result<bool> {
          return VERIFY_RESULT(ReadyIndicesCount(conn)) == kNumBackfills;
        },
        30s, "Wait for indices ready"));
    ASSERT_EQ(ASSERT_RESULT(BackfillingIndicesCount(conn)), 0);
    ASSERT_OK(RunProbeQuery(conn));

    auto rpc_short_block_unblocker = std::optional(ScopeExit([&rpc_short_block] {
      rpc_short_block.CountDown();
    }));
    auto& rpc_pool = GetTServerRPCWorkerPool();
    for (auto idx : std::views::iota(0U, rpc_blockers_count)) {
      free_blockers.acquire();
      ASSERT_TRUE(rpc_pool.EnqueueFunctor(
          [idx, &rpc_blockers, &block = idx < kFreeWorkers ? rpc_short_block : rpc_block,
           guard = MakeSharedFromMoveOnly(
               ScopeExit([&free_blockers] { free_blockers.release(); }))] {
            LOG(INFO) << "Start RPC worker occupation " << idx;
            rpc_blockers.CountDown();
            block.Wait();
            LOG(INFO) << "Finish RPC worker occupation " << idx;
          }));
    }
    ASSERT_TRUE(rpc_blockers.WaitFor(5s));
    // Make sure RPC workers occupation mechanism works as expected (i.e. no RPCs can be handled).
    ASSERT_NOK_PG_ERROR_CODE(RunProbeQuery(conn), YBPgErrorCode::YB_PG_QUERY_CANCELED);
    rpc_short_block_unblocker.reset();
    ASSERT_EQ(ASSERT_RESULT(BackfillingIndicesCount(conn)), 0);
    ASSERT_OK(RunProbeQuery(conn));

    auto master_backfill_calls =
        METRIC_handler_latency_yb_master_MasterDdl_BackfillIndex.Instantiate(
            cluster_->mini_master()->master()->metric_entity());
    const auto initial_calls_count = master_backfill_calls->TotalCount();
    backfill_phase_unblocker.reset();
    // Make sure backfill is started and some RPCs reached the master.
    ASSERT_OK(WaitFor(
        [&conn, &master_backfill_calls, initial_calls_count]() -> Result<bool> {
          return (master_backfill_calls->TotalCount() >= initial_calls_count + kFreeWorkers) &&
                 VERIFY_RESULT(BackfillingIndicesCount(conn)) == kNumBackfills;
        },
        30s, "Wait for backfilling"));

    ASSERT_OK(RunProbeQuery(conn));
    ASSERT_EQ(ASSERT_RESULT(BackfillingIndicesCount(conn)), kNumBackfills);
  }

  Status UpdateIndexBlockPhase(const std::optional<std::string>& phase) {
    return SET_FLAG(ysql_yb_test_block_index_phase, phase.value_or("none"));
  }

  rpc::ThreadPool& GetTServerRPCWorkerPool() {
    return cluster_->mini_tablet_servers().front()->server()->messenger()->ThreadPool();
  }

  static Result<uint64_t> ReadyIndicesCount(PGConn& conn) {
    return conn.FetchRow<PGUint64>(Format(
        "SELECT COUNT(*) FROM pg_index AS i JOIN pg_class AS c ON c.oid = i.indexrelid "
        "WHERE i.indisready AND c.relname LIKE '$0%'", kIndexPrefix));
  }

  static Result<uint64_t> BackfillingIndicesCount(PGConn& conn) {
    return conn.FetchRow<PGUint64>(
        "SELECT COUNT(*) FROM pg_stat_progress_create_index WHERE phase = 'backfilling'");
  }

  static Status RunProbeQuery(PGConn& conn) {
    RETURN_NOT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn.ExecuteFormat("SET LOCAL statement_timeout = $0", ToMilliseconds(3s)));
    auto status = ResultToStatus(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_class LIMIT 1"));
    RETURN_NOT_OK(conn.RollbackTransaction());
    return status;
  }
};

// The test checks index backfilling doesn't occupy RPC workers on local t-server for
// too long (till the end of backfilling) and server can handle another RPCs well during
// the backfilling.
// Note: Running in TSAN/ASAN is not necessary. Unit test code flow is very common and it is tested
//       well by other basic backfill tests.
TEST_F(PgIndexBackfillRPCWorkersUsageTest, YB_DISABLE_TEST_IN_SANITIZERS(RPCWorkersUsage)) {
  RunTest();
}

} // namespace yb::pgwrapper
