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

#include <algorithm>
#include <atomic>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <semaphore>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yb/client/client_fwd.h"
#include "yb/client/meta_cache.h"
#include "yb/client/table.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"
#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.h"
#include "yb/common/ysql_utils.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_types.pb.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/bounded_rocksdb_iterator.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/partition.h"

#include "yb/gutil/dynamic_annotations.h"

#include "yb/integration-tests/cluster_itest_util.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master_admin.pb.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/db/filename.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tablet_service.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_error.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/json_document.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/monotime.h"
#include "yb/util/range.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/string_case.h"
#include "yb/util/string_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/client/snapshot_test_util.h"

#include "yb/yql/pggate/ybc_pg_typedefs.h"
#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_bool(delete_intents_sst_files);
DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(enable_scan_choices_variable_bloom_filter);
DECLARE_bool(legacy_ybctid_batch_pagination);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(use_cross_split_key_detection_algorithm);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_bool(ysql_enable_write_pipelining);
DECLARE_int32(cleanup_split_tablets_interval_sec);
DECLARE_int32(intents_flush_max_delay_ms);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(ysql_client_read_write_timeout_ms);
DECLARE_int32(ysql_select_parallelism);
DECLARE_int64(db_block_size_bytes);
DECLARE_uint32(ddl_verification_timeout_multiplier);
DECLARE_uint64(post_split_compaction_input_size_threshold_bytes);
DECLARE_uint64(rpc_max_message_size);

DECLARE_bool(TEST_asyncrpc_common_response_check_fail_once);
DECLARE_bool(TEST_disable_flush_on_shutdown);
DECLARE_bool(TEST_pause_apply_tablet_split);
DECLARE_bool(TEST_pause_before_full_compaction);
DECLARE_bool(TEST_pause_perform_with_paging_state);
DECLARE_bool(TEST_skip_deleting_split_tablets);
DECLARE_bool(TEST_skip_partitioning_version_validation);
DECLARE_bool(TEST_skip_post_split_compaction);
DECLARE_double(TEST_simulate_lookup_partition_list_mismatch_probability);
DECLARE_int32(TEST_fetch_next_delay_ms);
DECLARE_int32(TEST_partitioning_version);
DECLARE_uint64(TEST_delay_before_get_locks_status_ms);
DECLARE_uint64(TEST_wait_row_mark_exclusive_count);

using yb::test::Partitioning;
using namespace std::literals;

namespace yb::pgwrapper {

// SQL helpers
namespace {

// Another name as YbcTableProperties is a pointer in ybc_pg_typedefs.h, it may be confusing.
using PgYbTableProperties = YbcTablePropertiesData;

// Fetches rows count with a simple request.
GetValueResult<PGUint64> FetchTableRowsCount(
    PGConn* conn, const std::string& table_name,
    const std::string& where_clause = std::string()) {
  return conn->FetchRow<PGUint64>(Format(
      "SELECT COUNT(*) FROM $0$1",
      table_name, where_clause.empty() ? where_clause : Format(" WHERE $0", where_clause)));
}

// Fetches table rel oid.
GetValueResult<PGOid> FetchTableRelOid(PGConn* conn, const std::string& table_name) {
  return conn->FetchRow<PGOid>(Format(
      "SELECT oid from pg_class WHERE relname='$0'", table_name));
}

// Fetch table's yb-specific properties.
Result<PgYbTableProperties> FetchYbTableProperties(PGConn* conn, Oid table_oid) {
  auto res = VERIFY_RESULT(conn->FetchMatrix(Format(
      "SELECT num_tablets, num_hash_key_columns, is_colocated, tablegroup_oid, colocation_id "
      "FROM yb_table_properties($0)", table_oid), 1, 5));
  PgYbTableProperties props;
  props.num_tablets = VERIFY_RESULT(GetValue<PGUint64>(res.get(), 0, 0));
  props.num_hash_key_columns = VERIFY_RESULT(GetValue<PGUint64>(res.get(), 0, 1));
  props.is_colocated = VERIFY_RESULT(GetValue<bool>(res.get(), 0, 2));
  props.tablegroup_oid =
      VERIFY_RESULT(GetValue<std::optional<PGOid>>(res.get(), 0, 3)).value_or(PgOid{});
  props.colocation_id =
      VERIFY_RESULT(GetValue<std::optional<PGOid>>(res.get(), 0, 4)).value_or(PgOid{});
  return props;
}

Result<PgYbTableProperties> FetchYbTableProperties(PGConn* conn, const std::string& table_name) {
  const auto table_oid = VERIFY_RESULT(FetchTableRelOid(conn, table_name));
  return FetchYbTableProperties(conn, table_oid);
}

// Fetch range partitioning clause.
GetValueResult<std::string> FetchRangeSplitClause(PGConn* conn, Oid table_oid) {
  return conn->FetchRow<std::string>(Format(
      "SELECT range_split_clause from yb_get_range_split_clause($0)", table_oid));
}

GetValueResult<std::string> FetchRangeSplitClause(PGConn* conn, const std::string& table_name) {
  const auto table_oid = VERIFY_RESULT(FetchTableRelOid(conn, table_name));
  return FetchRangeSplitClause(conn, table_oid);
}

// Specify indexscan_condition to force enable_indexscan.
Status SetEnableIndexScan(PGConn* conn, bool indexscan) {
  return conn->ExecuteFormat("SET enable_indexscan = $0", indexscan ? "on" : "off");
}

class TabletLookupFailureEmulator {
 public:
  TabletLookupFailureEmulator(
      PGConn conn, std::string&& update_query, std::atomic<size_t>& num_updates,
      tserver::TabletServerIf& tserver)
      : conn_(std::move(conn)), update_query_(std::move(update_query)),
        num_updates_(num_updates), tserver_(tserver) {
    update_thread_holder_.AddThread(
        [this, &stop = update_thread_holder_.stop_flag()] {
          SetFlagOnExit set_stop_on_exit(&stop);
          for (;;) {
            update_requests_.acquire();
            if (stop.load(std::memory_order_acquire)) {
              break;
            }
            ASSERT_OK(conn_.Execute(update_query_));
            performed_updates_.release();
        }
    });
    auto& sync_point = *SyncPoint::GetInstance();
    sync_point.EnableProcessing();
    sync_point.SetCallBack("BatcherFlushDone:Retry:1", [this](void*) {
      if (update_on_retry_requested_.exchange(false)) {
        PerformUpdate();
      }
    });
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_lookup_partition_list_mismatch_probability) =
        0.6;
  }

  ~TabletLookupFailureEmulator() {
    update_thread_holder_.stop_flag().store(true, std::memory_order_release);
    update_requests_.release();
    auto& sync_point = *SyncPoint::GetInstance();
    sync_point.DisableProcessing();
    sync_point.ClearAllCallBacks();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_lookup_partition_list_mismatch_probability) =
        0;
  }

  Status RequestFailureOnNextQuery(const std::string& namespace_id) {
    update_on_retry_requested_.store(true, std::memory_order_release);
    SCHECK(
        !update_thread_holder_.stop_flag().load(std::memory_order_acquire),
        IllegalState, "Update thread stopped unexpectedly");
    // Clear cache to trigger table lookups in next query.
    return tserver_.ClearMetacache(namespace_id);
  }

 private:
  using Semaphore = std::counting_semaphore<0xFFFF>;

  void PerformUpdate() {
    while (performed_updates_.try_acquire()) {}
    update_requests_.release();
    if (performed_updates_.try_acquire_for(10s * kTimeMultiplier)) {
      ++num_updates_;
    }
  }

  PGConn conn_;
  const std::string update_query_;
  std::atomic<size_t>& num_updates_;
  tserver::TabletServerIf& tserver_;
  std::atomic<bool> update_on_retry_requested_{false};
  Semaphore update_requests_{0};
  Semaphore performed_updates_{0};
  TestThreadHolder update_thread_holder_;
};

} // namespace

using TabletRecordsInfo =
    std::unordered_map<std::string, std::tuple<docdb::KeyBounds, ssize_t>>;

using client::UseCache;
using client::internal::RemoteTabletPtr;

class PgTabletSplitTest : public PgTabletSplitTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_split_tablets_interval_sec) = 1;

    PgTabletSplitTestBase::SetUp();
    // The bootstrap's table shows up in table listings, and its RPCs consume one-shot test flags.
    ASSERT_OK(WaitForListenNotifyBootstrap());
  }

  // Splits the last tablet for specified number of times.
  Status DoLastTabletSplitForTableWithSingleTablet(
      const std::string& table_name, size_t splits_number) {
    const auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table_name));
    const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(peers.size(), 1, IllegalState, "");

    RETURN_NOT_OK(WaitForAnySstFiles(cluster_.get(), peers.front()->tablet_id()));

    TabletSelector selector(splits_number, SelectLastTabletPolicy());
    selector.verifier = [&selector](const PartitionKeyTabletMap& tablets) -> Status {
      SCHECK_EQ(tablets.size(), selector.selections_count, IllegalState,
                "Number of tablets does not match number of selection.");
      return Status::OK();
    };

    return InvokeSplitsAndWaitForDataCompacted(
        table_id, [&selector](const auto& tablets) { return selector(tablets); });
  }

  Status WaitForIntentsAppliedAndFlush(tablet::TabletPeer* peer) {
    SCHECK_NOTNULL(peer);
    RETURN_NOT_OK(WaitForTableIntentsApplied(cluster_.get(), peer->tablet_metadata()->table_id()));
    auto tablet = peer->shared_tablet_maybe_null();
    SCHECK_NOTNULL(tablet);
    return tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly);
  }

  Status WaitForIntentsAppliedAndFlush() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get()));
    return cluster_->FlushTablets();
  }

  Result<RemoteTabletPtr> LookupTabletById(const TabletId& tablet_id,
                                           const std::shared_ptr<client::YBTable>& table = nullptr,
                                           UseCache use_cache = client::UseCache::kTrue) {
    auto deadline = ToCoarse(MonoTime::Now() + MonoDelta::FromSeconds(3 * kTimeMultiplier));
    auto remote_tablet_future = MakeFuture<Result<RemoteTabletPtr>>([&](auto callback) {
      client_->LookupTabletById(
          tablet_id, table, master::IncludeHidden::kFalse, master::IncludeDeleted::kFalse,
          deadline, [callback] (const auto& lookup_result) {
            callback(lookup_result);
          }, use_cache);
    });
    return VERIFY_RESULT(remote_tablet_future.get());
  }

  Result<RemoteTabletPtr> LookupTabletByKey(const std::shared_ptr<client::YBTable>& table,
                                            const std::string& partition_key) {
    auto deadline = ToCoarse(MonoTime::Now() + MonoDelta::FromSeconds(3 * kTimeMultiplier));
    return VERIFY_RESULT(client_->LookupTabletByKeyFuture(table, partition_key, deadline).get());
  }

  Result<std::unordered_set<TableId>> ListYsqlTableIds() {
    std::unordered_set<TableId> ids;
    for (const auto& table : VERIFY_RESULT(client_->ListTables())) {
      if (table.namespace_type() == YQL_DATABASE_PGSQL) {
        ids.insert(table.table_id());
      }
    }
    return ids;
  }

  // A DDL that populates a new relation does not always leave the new DocDB table under a name a
  // test can look up: an ALTER rewrite leaves both tables sharing the original's name, and a
  // matview refresh names its new heap internally. Diffing the catalog around the DDL does not
  // depend on naming.
  Result<std::vector<TableId>> TablesCreatedSince(const std::unordered_set<TableId>& before) {
    std::vector<TableId> created;
    for (const auto& table : VERIFY_RESULT(client_->ListTables())) {
      if (table.namespace_type() == YQL_DATABASE_PGSQL && !before.count(table.table_id())) {
        created.push_back(table.table_id());
      }
    }
    return created;
  }

  // Runs |ddl| inside an open transaction and checks that every DocDB table it creates is refused
  // for splitting until that transaction commits, and splittable once it has. A manual split drives
  // the check directly, which avoids having to grow a table past a size threshold.
  void AssertSplitHeldBackUntilCommit(PGConn* conn, const std::string& ddl) {
    SCOPED_TRACE(ddl);
    const auto before = ASSERT_RESULT(ListYsqlTableIds());

    ASSERT_OK(conn->Execute("BEGIN"));
    ASSERT_OK(conn->Execute(ddl));
    ASSERT_OK(cluster_->FlushTablets());

    const auto created = ASSERT_RESULT(TablesCreatedSince(before));
    ASSERT_FALSE(created.empty()) << "the statement created no DocDB table";
    for (const auto& table_id : created) {
      SCOPED_TRACE(table_id);
      // Split through the master admin RPC, the path yb-admin split_tablet takes. It is the entry
      // point that runs ValidateSplitCandidate; CatalogManager::SplitTablet(TabletId), which
      // PgTabletSplitTestBase::SplitTablet calls, schedules the split without validating it.
      const auto tablet_id = ASSERT_RESULT(GetOnlyTabletId(table_id));
      ASSERT_NOK_STR_CONTAINS(
          InvokeSplitTabletRpc(cluster_.get(), tablet_id),
          "creating transaction has not committed");
    }

    // Committing clears the DDL verifier state, so the new tables become eligible for splitting.
    ASSERT_OK(conn->Execute("COMMIT"));
    // Unless the new-relation fastpath is enabled for transaction blocks the rows sit in the
    // intents DB until the commit is applied, and the split needs a key from the regular DB.
    ASSERT_OK(WaitForIntentsAppliedAndFlush());
    for (const auto& table_id : created) {
      SCOPED_TRACE(table_id);
      const auto tablet_id = ASSERT_RESULT(GetOnlyTabletId(table_id));
      ASSERT_OK(InvokeSplitTabletRpc(cluster_.get(), tablet_id));
      ASSERT_OK(WaitForSplitCompletion(table_id));
    }
  }
};

TEST_F(PgTabletSplitTest, SplitDuringLongRunningTransaction) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT, v INT) SPLIT INTO 1 TABLETS;"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO t SELECT i, 1 FROM (SELECT generate_series(1, 10000) i) t2;"));

  ASSERT_OK(WaitForIntentsAppliedAndFlush());

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(conn.ExecuteFormat("UPDATE t SET v = 2 where k = $0;", i));
  }

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  ASSERT_OK(SplitSingleTablet(table_id));

  ASSERT_OK(WaitForSplitCompletion(table_id));

  SleepFor(FLAGS_cleanup_split_tablets_interval_sec * 10s * kTimeMultiplier);

  for (int i = 10; i < 20; ++i) {
    ASSERT_OK(conn.ExecuteFormat("UPDATE t SET v = 2 where k = $0;", i));
  }

  ASSERT_OK(conn.CommitTransaction());
}

// The below test asserts that the intent iterator created during conflict resolution rightly checks
// conflicts for the empty doc key and that it doesn't get initialized with the tablet's key bounds.
//
// Refer https://github.com/yugabyte/yugabyte-db/issues/22630 for details.
#ifndef NDEBUG
TEST_F(PgTabletSplitTest, TestConflictResolutionChecksConflictsAgainstEmptyKey) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1,10000), 0"));
  ASSERT_OK(cluster_->FlushTablets());

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(1, peers.size());
  const auto& parent_peer = peers[0];

  ASSERT_OK(WaitForAnySstFiles(parent_peer));
  auto tablet = ASSERT_RESULT(parent_peer->shared_tablet());
  const auto split_keys = ASSERT_RESULT(tablet->GetSplitKeys(kDefaultNumSplitParts));
  const auto& encoded_split_key = split_keys.encoded_keys.front();
  const auto doc_key_hash = ASSERT_RESULT(dockv::DecodeDocKeyHash(encoded_split_key)).value();

  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id));

  // Find a key belonging to the second child which has key bounds [encoded_split_key, )
  auto key = ASSERT_RESULT(conn.FetchRow<int32_t>(
      Format("SELECT k FROM t WHERE yb_hash_code(k) > $0 LIMIT 1", doc_key_hash)));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_EQ(0, ASSERT_RESULT(conn.FetchRow<int64>("SELECT COUNT(*) FROM t WHERE v=1")));

  yb::SyncPoint::GetInstance()->LoadDependency({
    {"ConflictResolver::Resolve", "TestConflictResolutionChecksConflictsAgainstEmptyKey"}});
  yb::SyncPoint::GetInstance()->ClearTrace();
  yb::SyncPoint::GetInstance()->EnableProcessing();

  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(Connect());
    // This update should be blocked until the above serializable transaction commits.
    return conn.ExecuteFormat("UPDATE t SET v=v+1 WHERE k=$0", key);
  });
  // Wait for the async transaction to detect conflicts.
  DEBUG_ONLY_TEST_SYNC_POINT("TestConflictResolutionChecksConflictsAgainstEmptyKey");
  // Serializable isolation guarantees that the count will remain 0.
  ASSERT_EQ(0, ASSERT_RESULT(conn.FetchRow<int64>("SELECT COUNT(*) FROM t WHERE v=1")));
  ASSERT_NE(status_future.wait_for(0ms), std::future_status::ready);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(status_future.get());
}
#endif // NDEBUG

TEST_F(PgTabletSplitTest, TestDisableSplitWhenTableIsBeingHidden) {
  // Create snapshot to prevent deletion and force table into hidden state.
  client::SnapshotTestUtil snapshot_util(*cluster_, client_->proxy_cache());
  ASSERT_RESULT(snapshot_util.CreateSchedule(
      "yugabyte", client::WaitSnapshot::kFalse, 2s, 5s));

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));
  ASSERT_OK(conn.Execute("CREATE INDEX idx on t(v) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(cluster_->FlushTablets());

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("idx"));
  const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(1, peers.size());
  const auto& parent_peer = peers[0];
  ASSERT_OK(WaitForAnySstFiles(parent_peer));

  // Synchronization to achieve the following order:
  // 1. drop table computes all tablets the delete rpc needs to be sent to
  // 2. attempt to split the tablet before the above delete rpcs get sent fails
  // 3. delete rpcs get sent to the tservers, and the table gets hidden once they succeed
  yb::SyncPoint::GetInstance()->LoadDependency({
    {
      "CatalogManager::DeleteOrHideTabletsAndSendRequests::Start",
      "TestDDLAmidstSplitExitsGracefully::1"
    },
    {
      "TestDDLAmidstSplitExitsGracefully::2",
      "CatalogManager::DeleteOrHideTabletsAndSendRequests::AddToMaps"
    }});
  yb::SyncPoint::GetInstance()->ClearTrace();
  yb::SyncPoint::GetInstance()->EnableProcessing();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ddl_verification_timeout_multiplier) = 0;

  auto log_waiter = StringWaiterLogSink("Marking table as HIDDEN: idx");
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(Connect());
    return conn.Execute("DROP INDEX idx");
  });
  TEST_SYNC_POINT("TestDDLAmidstSplitExitsGracefully::1");
  ASSERT_NOK_STR_CONTAINS(
      InvokeSplitsAndWaitForDataCompacted(table_id, TabletSelector(1, SelectFirstTabletPolicy())),
      "Table is in hide_state: HIDING; ignoring for splitting");
  TEST_SYNC_POINT("TestDDLAmidstSplitExitsGracefully::2");
  ASSERT_OK(status_future.get());

  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
}

class PgTabletSplitUncommittedDdlTest : public PgTabletSplitTest {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    PgTabletSplitTest::SetUp();
  }
};

// A DocDB table created by a transaction that has not committed is still being loaded, so
// splitting it is refused until that transaction commits. The tests below cover the DDL shapes
// that populate a brand new DocDB table, all of which the new-relation fastpath writes to directly
// and so can grow past a split threshold while the statement is still running.

TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileCtasIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE src(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO src SELECT i,i FROM generate_series(1, 10000) as i"));

  AssertSplitHeldBackUntilCommit(&conn, "CREATE TABLE clone AS SELECT * FROM src");
}

// Adding a primary key rewrites the table into a new DocDB table.
TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileAddPrimaryKeyIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));

  AssertSplitHeldBackUntilCommit(&conn, "ALTER TABLE t ADD PRIMARY KEY (k)");
}

// Dropping the primary key rewrites the table too, into one keyed by ybrowid.
TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileDropPrimaryKeyIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));

  AssertSplitHeldBackUntilCommit(&conn, "ALTER TABLE t DROP CONSTRAINT t_pkey");
}

// A materialized view is backed by its own DocDB table, populated by the defining query.
TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileMatviewCreationIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));

  AssertSplitHeldBackUntilCommit(&conn, "CREATE MATERIALIZED VIEW mv AS SELECT * FROM t");
}

// A nonconcurrent refresh is out of place: it builds a new DocDB table through make_new_heap and
// swaps it in at commit. (An in-place refresh, yb_refresh_matview_in_place, creates no new table
// and is therefore unaffected by the rule under test.)
TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileMatviewRefreshIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));
  ASSERT_OK(conn.Execute("CREATE MATERIALIZED VIEW mv AS SELECT * FROM t"));

  AssertSplitHeldBackUntilCommit(&conn, "REFRESH MATERIALIZED VIEW NONCONCURRENTLY mv");
}

// An index is a DocDB table of its own. A nonconcurrent build populates it inline, within the
// creating transaction, rather than through a separate backfill.
TEST_F_EX(PgTabletSplitTest, TestDisableSplitWhileIndexCreationIsUncommitted,
          PgTabletSplitUncommittedDdlTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i,i FROM generate_series(1, 10000) as i"));

  AssertSplitHeldBackUntilCommit(&conn, "CREATE INDEX NONCONCURRENTLY idx ON t(v)");
}

// Trigger a tablet split when a transaction has an outstanding statement in progress.
// The split will cause ops to be retried at the YBSession level.
TEST_F(PgTabletSplitTest, YB_DISABLE_TEST_IN_TSAN(SplitAmidstRunningTransaction)) {
  // Route YSQL transactional writes through the async-write path
  // (client::UseAsyncWrites). This is the path on which a racing WRITE_OP arriving
  // while a SPLIT_OP is pending could have its intents leaked into the source's intents
  // memtable via WriteOperation::AddedAsPending -> DoReplicated before the SplitOperation
  // filter rejected it -- see the targeted AsyncWriteRaceWithSplit reproducer for the
  // mechanism. Combined with the post-test restart below, this gives invariant-level
  // regression coverage of the bug in this broader split-under-load context.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_write_pipelining) = true;

  auto conn = ASSERT_RESULT(Connect());
  auto num_rows_str = "10000";
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT generate_series(1, $0), 0", num_rows_str));
  ASSERT_OK(WaitForIntentsAppliedAndFlush());

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // Reduce max batch size so as to increase chances of encountering a WriteRpc amidst split.
  ASSERT_OK(conn.Execute("SET ysql_session_max_batch_size=100"));
  ASSERT_OK(conn.Execute("UPDATE t SET v=v+10 where k >= 1"));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));

  auto status_future = std::async(std::launch::async, [&conn]() {
    return conn.Execute("UPDATE t SET v=v+100 WHERE k >= 1");
  });
  ASSERT_OK(WaitFor([&conn] () {
    return conn.IsBusy();
  }, 1s * kTimeMultiplier, "Wait for the request to be submitted to the query layer"));

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id));

  ASSERT_OK(status_future.get());
  auto row_count_str = ASSERT_RESULT(conn.FetchRowAsString("SELECT COUNT(*) FROM t WHERE v=110"));
  ASSERT_EQ(row_count_str, num_rows_str);

  ASSERT_OK(conn.Execute("ROLLBACK TO a"));
  row_count_str = ASSERT_RESULT(conn.FetchRowAsString("SELECT COUNT(*) FROM t WHERE v=110"));
  ASSERT_EQ(row_count_str, "0");
  ASSERT_OK(conn.CommitTransaction());

  // Restart the tserver to force a fresh bootstrap of the children. If the async-write
  // race ever leaked an intent past split_op_id into the source's intents flushed_frontier,
  // CreateSplitChildTablet's checkpoint would propagate it into the children, and the children's
  // bootstrap would fail the prev_op_id >= committed_op_id SCHECK in
  // TabletBootstrap::PlaySegments. With the fix in RaftConsensus::AppendNewRoundsToQueueUnlocked,
  // no such intent is ever written, so the children inherit a clean frontier and bootstrap
  // succeeds.
  auto* tserver = cluster_->mini_tablet_server(0);
  ASSERT_OK(tserver->Restart());
  ASSERT_OK(tserver->WaitStarted());

  ASSERT_OK(WaitForTableActiveTabletLeadersPeers(
      cluster_.get(), table_id, /* num_active_leaders = */ 2));

  auto verify_conn = ASSERT_RESULT(Connect());
  // After ROLLBACK TO a + COMMIT, all rows hold v = 10 (the result of the first UPDATE).
  // We re-check that here against the bootstrapped children.
  const auto post_restart_count = ASSERT_RESULT(
      verify_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t WHERE v=10"));
  ASSERT_EQ(post_restart_count, 10000);
}

// Make sure parent tablet shutdown does not crash during long scans and does not abort them.
TEST_F(PgTabletSplitTest, SplitDuringLongScan) {
  constexpr auto kScanAfterSplitDuration = 65s;
  constexpr auto kNumRows = 1000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_client_read_write_timeout_ms) =
      narrow_cast<int32_t>(ToMilliseconds(kScanAfterSplitDuration + 60s));

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t(test_key INT, v INT) SPLIT INTO 1 TABLETS;"));

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, 1 FROM (SELECT generate_series(1, $0) i) t2;", kNumRows));

  ASSERT_OK(cluster_->FlushTablets());
  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_ms) =
      narrow_cast<int32_t>(ToMilliseconds(kScanAfterSplitDuration + 60s) / kNumRows);

  std::atomic<bool> scan_finished = false;

  std::thread counter([&] {
    LOG(INFO) << "Starting scan...";
    const auto rows_count_result = FetchTableRowsCount(&conn, "t");
    scan_finished = true;
    ASSERT_OK(rows_count_result);
    LOG(INFO) << "Rows count: " << *rows_count_result;
    ASSERT_EQ(kNumRows, *rows_count_result);
  });

  // Wait for test tablet scan start. It could be delayed, because FLAGS_TEST_fetch_next_delay_ms
  // impacts master perf as well.
  RegexWaiterLogSink log_waiter(R"#(.*Delaying read for.*test_key.*)#");
  ASSERT_OK(log_waiter.WaitFor(30s));

  ASSERT_OK(SplitSingleTablet(table_id));

  LOG(INFO) << "Started tablet split";

  const auto scan_deadline = CoarseMonoClock::Now() + kScanAfterSplitDuration;
  while (!scan_finished && CoarseMonoClock::Now() < scan_deadline + 1s) {
    SleepFor(100ms);
  }
  LOG(INFO) << "scan_finished: " << scan_finished;
  ASSERT_GT(CoarseMonoClock::Now(), scan_deadline)
      << "Expected for scan to run for slightly longer than " << AsString(kScanAfterSplitDuration)
      << " after split";

  LOG(INFO) << "Waiting for scan to complete...";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_ms) = 0;
  counter.join();

  ASSERT_OK(WaitForSplitCompletion(table_id));
}

// Runs an index scan over a wide row table and splits the main table's only tablet in the middle.
// An index scan fetches the main table rows by batched ybctid; wide payloads push a single batch
// past the response size limit, so the fetch has to paginate mid-batch.
class PgWideRowIndexScanSplitTest : public PgTabletSplitTest {
 protected:
  // k, i, length(payload)
  using Row = std::tuple<int32_t, int32_t, int32_t>;

  static constexpr int32_t kNumRows = 400;
  static constexpr int32_t kPayloadSize = 64 * 1024;
  // Below kNumRows, so the index scan spans several pages. That gives the scan a continuation
  // request to be parked on, which is how the split is made to land mid-scan.
  static constexpr int32_t kFetchRowLimit = 100;
  // Well below kFetchRowLimit * kPayloadSize, so one index page's worth of main table rows does not
  // fit into a single response and the batched ybctid fetch is forced to paginate.
  static constexpr size_t kFetchSizeLimit = 1_MB;

  static constexpr std::string_view kQuery {
      "/*+ IndexScan(t t_i_idx) */ SELECT k, i, length(payload) FROM t ORDER BY i"};

  // Make comma separated list of values from start to end for an IN clause.
  static std::string MakeInValues(int32_t start, int32_t end) {
    std::ostringstream values;
    for (int32_t i = start; i <= end; ++i) {
      if (i > start) {
        values << ", ";
      }
      values << i;
    }
    return values.str();
  }

  Result<TableId> CreateWideRowTableWithIndex(
      PGConn* conn, const std::string& primary_key = "k ASC") {
    RETURN_NOT_OK(conn->ExecuteFormat(
        "CREATE TABLE t(k INT, i INT, payload TEXT, PRIMARY KEY ($0))", primary_key));
    RETURN_NOT_OK(conn->Execute("CREATE INDEX t_i_idx ON t(i ASC)"));
    RETURN_NOT_OK(conn->ExecuteFormat(
        "INSERT INTO t SELECT i, i * 2 % 201, repeat('x', $0) FROM generate_series(0, $1) i",
        kPayloadSize, kNumRows - 1));

    const auto table_id = VERIFY_RESULT(GetTableIDFromTableName("t"));
    const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(peers.size(), 1, IllegalState, "Expected the table to have a single tablet");
    RETURN_NOT_OK(WaitForIntentsAppliedAndFlush());
    RETURN_NOT_OK(WaitForAnySstFiles(peers.front()));
    return table_id;
  }

  // Returns the outcome of the scan itself; infrastructure failures are returned as their own
  // statuses, so callers expecting the scan to fail should also check the error message.
  Result<std::vector<Row>> IndexScanAcrossSplit(
      PGConn* conn, const TableId& table_id,
      std::string_view query = kQuery, std::string_view index = "t_i_idx",
      int32_t fetch_row_limit = kFetchRowLimit, size_t fetch_size_limit = kFetchSizeLimit) {
    RETURN_NOT_OK(conn->ExecuteFormat("SET yb_fetch_row_limit = $0", fetch_row_limit));
    RETURN_NOT_OK(conn->ExecuteFormat("SET yb_fetch_size_limit = $0", fetch_size_limit));

    // Also warms up the relcache, so that the request parked below is the scan's own rather than a
    // catalog read issued by the same backend.
    const auto plan = VERIFY_RESULT(conn->FetchAllAsString(Format("EXPLAIN $0", query)));
    SCHECK_FORMAT(
        plan.find(Format("Index Scan using $0 on t", index)) != std::string::npos, IllegalState,
        "Query does not use an index scan: $0", plan);

    Result<std::vector<Row>> rows = STATUS(Uninitialized, "");
    {
      StringWaiterLogSink pause_waiter("Pausing due to flag TEST_pause_perform_with_paging_state");
      TestThreadHolder threads;
      // Declared after `threads` so it runs before they are joined: an early return has to release
      // the parked request, otherwise joining the scan thread would hang.
      auto resume_on_exit = ScopeExit([] {
        ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_paging_state) = false;
      });

      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_paging_state) = true;
      threads.AddThreadFunctor([conn, &rows, &query] {
        rows = conn->FetchRows<int32_t, int32_t, int32_t>(static_cast<std::string>(query));
      });

      // Parks on the continuation request for the second index page. By then the first page's rows
      // have been fetched from the parent tablet, so the split lands in the middle of the scan
      // rather than before or after it.
      RETURN_NOT_OK(pause_waiter.WaitFor(60s * kTimeMultiplier));

      RETURN_NOT_OK(SplitSingleTablet(table_id));
      RETURN_NOT_OK(WaitForSplitCompletion(table_id));
    }
    return rows;
  }

  static void CheckAllRowsOnce(const std::vector<Row>& rows, int32_t expected_num_rows) {
    std::map<int32_t, int> counts;
    for (const auto& [k, i, payload_length] : rows) {
      ++counts[k];
    }
    int duplicates = 0;
    int missing = 0;
    for (int32_t n = 0; n < expected_num_rows; ++n) {
      auto it = counts.find(n);
      if (it == counts.end()) {
        ++missing;
      } else {
        duplicates += it->second - 1;
      }
    }
    LOG(INFO) << "Rows: " << rows.size() << ", duplicates: " << duplicates
              << ", missing: " << missing;
    ASSERT_EQ(duplicates, 0);
    ASSERT_EQ(missing, 0);
    ASSERT_EQ(rows.size(), static_cast<size_t>(expected_num_rows));
  }
};

// Ordered scan by secondary index.

// New pagination correctly handles scan across a split.
TEST_F(PgWideRowIndexScanSplitTest, BatchAfterSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = false;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// Legacy pagination fails if encounters missing keys.
TEST_F(PgWideRowIndexScanSplitTest, LegacyBatchFailsAfterSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = true;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto result = IndexScanAcrossSplit(&conn, table_id);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().ToString(), "Some keys were not found, it is unsafe to paginate");
}

// The case when batch splits in the middle of the scan.
// Higher limit allows to read all the rows from the index, so the scan stops for tablet split in
// the middle of the base table scan.
TEST_F(PgWideRowIndexScanSplitTest, MidBatchSplitIndexed) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = false;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto rows = ASSERT_RESULT(
      IndexScanAcrossSplit(&conn, table_id, kQuery, "t_i_idx", kNumRows));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// Ordered pagination fails in legacy mode.
TEST_F(PgWideRowIndexScanSplitTest, LegacyMidBatchSplitIndexed) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = true;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto result = IndexScanAcrossSplit(&conn, table_id, kQuery, "t_i_idx", kNumRows);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().ToString(), "Some keys were not found, it is unsafe to paginate");
}

// The IN list is on a part of the PK, so it is not converted to a list of keys, and each tablet
// gets the whole list. The tablet splits between two pages, so the next pages start in the
// children.
TEST_F(PgWideRowIndexScanSplitTest, PartialKeyInListSplitBetweenPages) {
  const auto values = MakeInValues(-1, kNumRows);
  const std::vector<std::string> queries = {
    Format("SELECT k, i, length(payload) FROM t WHERE k IN ($0) ORDER BY k", values),
    Format("SELECT k, i, length(payload) FROM t WHERE k IN ($0)", values),
    Format("/*+ YbBatchedNL(v t) Leading((v t)) IndexScan(t t_pkey) */ "
           "SELECT k, i, length(payload) FROM generate_series(-1, $0) v, t WHERE k = v", kNumRows),
  };
  for (const auto& query : queries) {
    SCOPED_TRACE(query.substr(query.size() - 60));
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS t"));
    const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn, "k ASC, i ASC"));
    const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id, query, "t_pkey"));
    ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
  }
}

class PgWideRowIndexScanSplitTestP :
    public PgWideRowIndexScanSplitTest, public ::testing::WithParamInterface<bool> {
 protected:
  void SetUp() override {
    PgWideRowIndexScanSplitTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = GetParam();
  }
};

INSTANTIATE_TEST_CASE_P(PgWideRowIndexScanSplit, PgWideRowIndexScanSplitTestP, ::testing::Bool());

// Unordered scan pagination is safe, as the keys are ordered internally. Once scan reaches a key
// from the sibling, no key will be found and scan will proceed to the end of the keys to be
// forwarded to the next tablet without popping.
TEST_P(PgWideRowIndexScanSplitTestP, BatchAfterSplitUnordered) {
  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const std::string query =
      "/*+ IndexScan(t t_i_idx) */ SELECT k, i, length(payload) FROM t WHERE i >= 0";
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id, query));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// The IN condition on PK is converted to a list of unordered keys.
// Scan by PK starts before the split, gets stopped when it paginates, then continues to scan
// children tablets. Tests make sure there are no gaps and duplicate rows due to overlap.

// Due to low limit scan paginates early and continues with the lower child tablet.
TEST_P(PgWideRowIndexScanSplitTestP, MidBatchLowerSplitIn) {
  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  auto query = Format(
      "SELECT k, i, length(payload) FROM t WHERE k IN ($0)", MakeInValues(0, kNumRows - 1));
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id, query, "t_pkey"));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// Higher limits make the scan to paginate when on the upper child tablet.
TEST_P(PgWideRowIndexScanSplitTestP, MidBatchUpperSplitIn) {
  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  auto query = Format(
      "SELECT k, i, length(payload) FROM t WHERE k IN ($0)", MakeInValues(0, kNumRows - 1));
  const size_t fetch_size_limit = (kNumRows - 1) * kPayloadSize;
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(
      &conn, table_id, query, "t_pkey", kNumRows, fetch_size_limit));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// Same as above, with missing keys in the IN clause.
TEST_P(PgWideRowIndexScanSplitTestP, MidBatchLowerSplitInWithMissing) {
  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  auto query = Format(
      "SELECT k, i, length(payload) FROM t WHERE k IN ($0)", MakeInValues(-1, kNumRows));
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id, query, "t_pkey"));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

TEST_P(PgWideRowIndexScanSplitTestP, MidBatchUpperSplitInWithMissing) {
  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  auto query = Format(
      "SELECT k, i, length(payload) FROM t WHERE k IN ($0)", MakeInValues(-1, kNumRows));
  const size_t fetch_size_limit = (kNumRows - 1) * kPayloadSize;
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(
      &conn, table_id, query, "t_pkey", kNumRows, fetch_size_limit));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// For some reason BNL sets up forward direction on the inner scan.
// We skip legacy tests for those cases, since it fails very first pagination attempt.
// No chance to catch the scan in the middle to split the tablet.
TEST_F(PgWideRowIndexScanSplitTest, MidBatchLowerSplitOrderedBNL) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = false;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto query = Format(
      "/*+ YbBatchedNL(t v) */ SELECT k, i, length(payload) "
      "FROM t, generate_series(-1, $0) v WHERE k = v", kNumRows);
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(&conn, table_id, query, "t_pkey"));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

// Same as above, but with fetch size to fit the whole lower child tablet, and a part of the upper
// child tablet into one page
TEST_F(PgWideRowIndexScanSplitTest, MidBatchUpperSplitOrderedBNL) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_legacy_ybctid_batch_pagination) = false;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_id = ASSERT_RESULT(CreateWideRowTableWithIndex(&conn));

  const auto query = Format(
      "/*+ YbBatchedNL(t v) */ SELECT k, i, length(payload) "
      "FROM t, generate_series(-1, $0) v WHERE k = v", kNumRows);
  const size_t fetch_size_limit = (kNumRows - 1) * kPayloadSize;
  const auto rows = ASSERT_RESULT(IndexScanAcrossSplit(
      &conn, table_id, query, "t_pkey", kNumRows, fetch_size_limit));
  ASSERT_NO_FATALS(CheckAllRowsOnce(rows, kNumRows));
}

#ifndef NDEBUG
// Repro for https://github.com/yugabyte/yugabyte-db/issues/18387.
// The test checks that we are getting the expected error if an operation is failing several
// times in a row: in this case it is expected to get the latest error status.
// The test reproduces two failure. The first failure is happening after a tablet has been split
// and the request should be forwarded to the one of its children. The second failure is generated
// synthetically in AsyncRpcBase::CommonResponseCheck(). Before the fix, the test fails with
// DCHECK_EQ(response.error_status().size(), 1) in pg_client_session.cc:HandleResponse() due to
// PgsqlResponsePB::error_status contains two entries because this collection was not cleaned
// before the retry in the original change (where error_status has been introduced).
TEST_F(PgTabletSplitTest, CommonResponseCheckFailureAfterOperationRetry) {
  constexpr auto kNumRows = 100;

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, 1 FROM (SELECT generate_series(1, $0) i) t2;", kNumRows));

  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(1, peers.size());

  // Flush tablets and make sure SST files have appeared to be able to split.
  ASSERT_OK(cluster_->FlushTablets());
  ASSERT_OK(WaitForAnySstFiles(peers.front()));

  ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));

  yb::SyncPoint::GetInstance()->SetCallBack("BatcherFlushDone:Retry:1", [&](void* arg) {
    LOG(INFO) << "Batcher retry detected: setting flag to fail retry.";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_common_response_check_fail_once) = true;
  });
  SyncPoint::GetInstance()->EnableProcessing();

  // Select and stop on retry
  auto result = conn.Fetch("SELECT * FROM t");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "CommonResponseCheck test runtime error");

  yb::SyncPoint::GetInstance()->DisableProcessing();
  yb::SyncPoint::GetInstance()->ClearAllCallBacks();
}
#endif // NDEBUG

// Checks IN-list reads of a split child before post-split compaction, while its SST
// files still hold the parent's data. The second child gets IN values from the first
// child's key range in two cases: a connection that cached the partitions before
// the split, and an ordered scan of a range-partitioned table. The test pauses
// post-split compaction to keep the children in this state. Covers GH #36918.
class PgTabletSplitInListTest : public PgTabletSplitTest {
 protected:
  void TestInListReadOfSplitChildBeforePostSplitCompaction(bool range_partitioned);
};

void PgTabletSplitInListTest::TestInListReadOfSplitChildBeforePostSplitCompaction(
    bool range_partitioned) {
  // Left keys have a hash below kLeftHashLimit and right keys above kRightHashLimit (1/8 and 7/8
  // of the hash range), so the split near the middle puts them in different children.
  constexpr int kLeftHashLimit = 8192;
  constexpr int kRightHashLimit = 57344;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;
  // Unpause compaction even if the test fails early, so the cluster can shut down.
  auto resume_compaction = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  });

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE t(h INT, r INT, v INT NOT NULL, s INT, $0",
      range_partitioned ? "PRIMARY KEY(h ASC, r ASC))"
                        : "PRIMARY KEY((h) HASH, r ASC)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t(h, r, v) SELECT i, 1, i FROM generate_series(1, 1000) i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush());

  // Keys from both ends of the table, so they go to different children. The split point is
  // checked below.
  const auto left = ASSERT_RESULT(conn.FetchRows<int32_t>(range_partitioned
      ? std::string("SELECT h FROM t ORDER BY h LIMIT 2")
      : Format("SELECT h FROM t WHERE yb_hash_code(h) < $0 ORDER BY yb_hash_code(h), h LIMIT 2",
               kLeftHashLimit)));
  const auto right = ASSERT_RESULT(conn.FetchRows<int32_t>(range_partitioned
      ? std::string("SELECT h FROM t ORDER BY h DESC LIMIT 5")
      : Format("SELECT h FROM t WHERE yb_hash_code(h) > $0 ORDER BY yb_hash_code(h), h LIMIT 5",
               kRightHashLimit)));
  ASSERT_EQ(left.size(), 2U);
  ASSERT_EQ(right.size(), 5U);
  std::string in_list;
  for (const auto& keys : {left, right}) {
    for (auto key : keys) {
      in_list += (in_list.empty() ? "" : ", ") + AsString(key);
    }
  }

  // A second SST file with rows only for left[1] and right[0]. The scan skips it for left[0] and
  // seeks it again at left[1]. Its right[0] row must still be returned.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t(h, r, v) VALUES ($0, 2, 0), ($1, 2, 0)", left[1], right[0]));
  ASSERT_OK(WaitForIntentsAppliedAndFlush());
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  {
    const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    ASSERT_EQ(peers.size(), 1U);
    ASSERT_EQ(
        ASSERT_RESULT(peers.front()->shared_tablet())->regular_db()->GetCurrentVersionNumSSTFiles(),
        2U);
  }
  // 2 left keys, 5 right keys, and the rows with r = 2 for left[1] and right[0].
  std::vector<int32_t> expected_rows = left;
  expected_rows.insert(expected_rows.end(), right.begin(), right.end());
  expected_rows.push_back(left[1]);
  expected_rows.push_back(right[0]);
  std::sort(expected_rows.begin(), expected_rows.end());
  auto sorted = [](std::vector<int32_t> rows) {
    std::sort(rows.begin(), rows.end());
    return rows;
  };

  const auto select = Format("SELECT h FROM t WHERE h IN ($0)", in_list);
  auto stale_conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(sorted(ASSERT_RESULT(stale_conn.FetchRows<int32_t>(select))), expected_rows);
  // This connection caches the partitions before the split and reads again only after post-split
  // compaction.
  auto stale_after_compaction_conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(sorted(ASSERT_RESULT(stale_after_compaction_conn.FetchRows<int32_t>(select))),
            expected_rows);
  auto txn_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(txn_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(txn_conn.ExecuteFormat("UPDATE t SET s = 1 WHERE h IN ($0)", in_list));

  ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));
  std::string split_key;
  for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_id)) {
    const auto& meta = *peer->tablet_metadata();
    ASSERT_FALSE(meta.rocksdb_parent_data_compacted()) << peer->tablet_id();
    if (!meta.partition()->partition_key_start().empty()) {
      split_key = meta.partition()->partition_key_start();
    }
  }
  ASSERT_FALSE(split_key.empty());
  // Check the split point from metadata, without reading the table.
  if (range_partitioned) {
    auto encode = [](int32_t h, int32_t r) {
      return dockv::DocKey(dockv::KeyEntryValues{
          dockv::KeyEntryValue::Int32(h), dockv::KeyEntryValue::Int32(r)}).Encode();
    };
    // The largest left row is (left[1], 2). right is in descending order, so its smallest row is
    // (right.back(), 1).
    ASSERT_LT(encode(left.back(), 2).AsSlice().compare(split_key), 0);
    ASSERT_GE(encode(right.back(), 1).AsSlice().compare(split_key), 0);
  } else {
    const auto split_hash = dockv::PartitionSchema::DecodeMultiColumnHashValue(split_key);
    ASSERT_GE(split_hash, kLeftHashLimit);
    ASSERT_LE(split_hash, kRightHashLimit);
  }

  // Connects after the split. Usually the tserver has not refreshed its cached partitions yet, so
  // this connection also gets the parent's partition. If the refresh happens first, this read
  // passes even without the fix. The stale_conn read below always hits the bug.
  auto fresh_conn = ASSERT_RESULT(Connect());
  EXPECT_EQ(sorted(ASSERT_RESULT(fresh_conn.FetchRows<int32_t>(select))), expected_rows)
      << "Loaded the table after the split";
  EXPECT_EQ(sorted(ASSERT_RESULT(stale_conn.FetchRows<int32_t>(select))), expected_rows)
      << "Stale partitions";
  // Connects after the reads above refreshed the tserver's partitions. A plain IN read then sends
  // each child only its own keys, so it passes even without the fix.
  auto late_conn = ASSERT_RESULT(Connect());
  EXPECT_EQ(sorted(ASSERT_RESULT(late_conn.FetchRows<int32_t>(select))), expected_rows)
      << "Fresh partitions";
  if (range_partitioned) {
    // An ordered scan sends the whole IN list in one read, so the second child gets left keys even
    // with fresh partitions.
    EXPECT_EQ(ASSERT_RESULT(late_conn.FetchRows<int32_t>(select + " ORDER BY h")), expected_rows)
        << "Ordered, fresh partitions";
  }
  // Without the fix, the second child finds no rows in the regular DB and builds them from this
  // transaction's own changes only. Then v is NULL, and the UPDATE fails the NOT NULL constraint.
  const auto updated = txn_conn.FetchRows<int32_t>(
      Format("UPDATE t SET s = 2 WHERE h IN ($0) RETURNING h", in_list));
  if (updated.ok()) {
    EXPECT_EQ(sorted(*updated), expected_rows) << "Updated in the transaction";
  } else {
    ADD_FAILURE() << "Update in the transaction: " << updated.status();
  }
  ASSERT_OK(txn_conn.RollbackTransaction());

  // After post-split compaction the child has only its own data, so even stale partitions read
  // correctly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  std::vector<TabletId> child_ids;
  for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_id)) {
    child_ids.push_back(peer->tablet_id());
  }
  ASSERT_OK(WaitForPeersPostSplitCompacted(cluster_.get(), child_ids));
  EXPECT_EQ(sorted(ASSERT_RESULT(stale_after_compaction_conn.FetchRows<int32_t>(select))),
            expected_rows) << "Stale partitions after compaction";
}

TEST_F_EX(PgTabletSplitTest, InListReadOfHashSplitChildBeforePostSplitCompaction,
          PgTabletSplitInListTest) {
  ASSERT_NO_FATALS(TestInListReadOfSplitChildBeforePostSplitCompaction(
      /* range_partitioned= */ false));
}

TEST_F_EX(PgTabletSplitTest, InListReadOfRangeSplitChildBeforePostSplitCompaction,
          PgTabletSplitInListTest) {
  ASSERT_NO_FATALS(TestInListReadOfSplitChildBeforePostSplitCompaction(
      /* range_partitioned= */ true));
}

// Counts the targets that variable bloom filter scans of user tables stop at. For each of them the
// scan updates the filter key and the upper bound, and seeks. Seek metrics don't show stops that
// bloom filters or key bounds make cheap.
class ScanTargetCounter {
 public:
  // Keys of catalog tables start with a cotable id, so the pattern doesn't match them.
  ScanTargetCounter()
      : sink_(".*current_scan_target: DocKey\\(\\[\\], \\[.*, need update: 1.*") {
    google::SetVLOGLevel("hybrid_scan_choices", 4);
  }

  ~ScanTargetCounter() {
    google::SetVLOGLevel("hybrid_scan_choices", 0);
  }

  int64_t Get() { return sink_.GetEventCount(); }

 private:
  RegexWaiterLogSink sink_;
};

// Checks that a scan with an IN list on the first key column of a range-sharded table doesn't try
// the values past the end of each tablet.
TEST_F_EX(PgTabletSplitTest, InListScanStopsAtTabletEnd, PgTabletSplitInListTest) {
  constexpr int kNumTablets = 8;
  constexpr int kRowsPerTablet = 100;
  constexpr int kValuesPerTablet = 4;
  constexpr int kNumValues = kNumTablets * kValuesPerTablet;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = true;

  std::string split_points;
  for (int i = 1; i < kNumTablets; ++i) {
    split_points += Format("$0($1)", i == 1 ? "" : ", ", i * kRowsPerTablet);
  }
  auto conn = ASSERT_RESULT(Connect());
  // An IN list that binds the whole key is sent as ybctids and doesn't use scan choices, so the key
  // has a second column.
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE t (k INT, r INT, PRIMARY KEY (k ASC, r ASC)) SPLIT AT VALUES ($0)",
      split_points));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, i FROM generate_series(0, $0) i", kNumTablets * kRowsPerTablet - 1));

  auto in_list = [](int first, int last, int step) {
    std::string result;
    for (int value = first; value <= last; value += step) {
      result += Format("$0$1", result.empty() ? "" : ", ", value);
    }
    return result;
  };
  auto count_targets = [&conn](
      const std::string& values, int64_t expected_rows,
      const char* query_format = "SELECT k, r FROM t WHERE k IN ($0)") -> Result<int64_t> {
    const auto query = Format(query_format, values);
    // Load the catalog and wait for the inserted rows to be applied, so they don't add stops.
    RETURN_NOT_OK(conn.Fetch(query));
    ScanTargetCounter counter;
    const auto rows = VERIFY_RESULT((conn.FetchRows<int32_t, int32_t>(query)));
    SCHECK_EQ(rows.size(), expected_rows, IllegalState, "Wrong number of rows");
    return counter.Get();
  };

  // Each tablet has the same number of values. The scan of a tablet stops at its own values only.
  constexpr int kStep = kRowsPerTablet / kValuesPerTablet;
  EXPECT_EQ(ASSERT_RESULT(count_targets(
      in_list(kStep / 2, kNumTablets * kRowsPerTablet - 1, kStep), kNumValues)), kNumValues);

  // The first and the last tablet have values, and the tablets between them have none. Their scans
  // are past the end of the tablet from the start.
  constexpr int kLastTabletStart = (kNumTablets - 1) * kRowsPerTablet;
  const auto first_tablet_values = in_list(1, 4, 1) + ", ";
  EXPECT_EQ(ASSERT_RESULT(count_targets(
      first_tablet_values + in_list(kLastTabletStart + 1, kLastTabletStart + 4, 1), 8)), 8);

  // The first value of the last tablet is its split point. A split point can be inside a value, so
  // the scan of the previous tablet stops at this value too, but not at the values after it.
  EXPECT_EQ(ASSERT_RESULT(count_targets(
      first_tablet_values + in_list(kLastTabletStart, kLastTabletStart + 3, 1), 8)), 9);

  // The requests of an ordered scan and of a batched nested loop join don't have the ends of the
  // tablets.
  const auto all_values = in_list(kStep / 2, kNumTablets * kRowsPerTablet - 1, kStep);
  EXPECT_EQ(ASSERT_RESULT(count_targets(
      all_values, kNumValues, "SELECT k, r FROM t WHERE k IN ($0) ORDER BY k")), kNumValues);
  EXPECT_EQ(ASSERT_RESULT(count_targets(
      all_values, kNumValues,
      "/*+ YbBatchedNL(j t) Leading((j t)) */ "
      "SELECT t.k, t.r FROM unnest(ARRAY[$0]) AS j(x) JOIN t ON t.k = j.x")), kNumValues);

  // All values are in one tablet, so no scan has values past the end of its tablet.
  EXPECT_EQ(ASSERT_RESULT(count_targets(in_list(110, 119, 1), 10)), 10);
}

// Checks that IN list scans which finish at the end of a tablet return the same rows as a filter
// over the whole table, including with split points inside a value of the first key column.
TEST_F_EX(PgTabletSplitTest, InListScanRowsWithTabletEnds, PgTabletSplitInListTest) {
  constexpr int kNumLists = RegularBuildVsSanitizers(3, 1);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = true;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE colocated_db WITH COLOCATION = true"));
  auto colocated_conn = ASSERT_RESULT(ConnectToDB("colocated_db"));

  constexpr auto kColumns = "a INT, b INT, c INT, v INT";
  const std::vector<std::pair<PGConn*, std::string>> tables = {
    // The split points are inside values 3 and 6 of a, and between values 8 and 9.
    {&conn, Format("asc_t ($0, PRIMARY KEY (a ASC, b ASC, c ASC)) SPLIT AT VALUES "
                   "((3, 4), (3, 7, 2), (6, 1), (9), (12, 9, 3))", kColumns)},
    {&conn, Format("desc_t ($0, PRIMARY KEY (a DESC, b DESC, c ASC)) SPLIT AT VALUES "
                   "((12, 5), (9), (6, 7, 2), (6, 2), (3, 4, 1))", kColumns)},
    {&conn, Format("mixed_t ($0, PRIMARY KEY (a ASC, b DESC, c ASC)) SPLIT AT VALUES "
                   "((3, 7), (3, 4, 2), (6, 8), (9), (12, 3, 1))", kColumns)},
    {&conn, Format("hash_t ($0, PRIMARY KEY ((a) HASH, b ASC, c ASC)) SPLIT INTO 5 TABLETS",
                   kColumns)},
    // Other tables of the same tablet have rows before and after the rows of colo_t.
    {&colocated_conn, Format("colo_before ($0, PRIMARY KEY (a ASC, b ASC, c ASC))", kColumns)},
    {&colocated_conn, Format("colo_t ($0, PRIMARY KEY (a ASC, b ASC, c ASC))", kColumns)},
    {&colocated_conn, Format("colo_after ($0, PRIMARY KEY (a ASC, b ASC, c ASC))", kColumns)},
  };

  auto fetch = [](PGConn& c, const std::string& query) -> Result<std::vector<std::string>> {
    auto rows = StringSplit(VERIFY_RESULT(c.FetchAllAsString(query, ",", "\n")), '\n');
    return rows;
  };
  auto sorted = [](std::vector<std::string> rows) {
    std::sort(rows.begin(), rows.end());
    return rows;
  };

  for (auto* c : {&conn, &colocated_conn}) {
    ASSERT_OK(c->Execute("SET enable_seqscan = off"));
    ASSERT_OK(c->Execute("SET enable_hashjoin = off"));
    ASSERT_OK(c->Execute("SET enable_mergejoin = off"));
    ASSERT_OK(c->Execute("SET enable_material = off"));
    ASSERT_OK(c->Execute("SET yb_bnl_batch_size = 1024"));
  }
  for (const auto& [c, definition] : tables) {
    const auto name = definition.substr(0, definition.find(' '));
    ASSERT_OK(c->ExecuteFormat("CREATE TABLE $0", definition));
    // Leave gaps, so that some IN values have no rows.
    ASSERT_OK(c->ExecuteFormat(
        "INSERT INTO $0 SELECT a, b, c, a * 100 + b * 10 + c "
        "FROM generate_series(1, 14) a, generate_series(1, 9) b, generate_series(1, 3) c "
        "WHERE a <> 5 AND (a + b + c) % 4 <> 0", name));
  }
  ASSERT_OK(WaitForIntentsAppliedAndFlush());

  // $0 is the table, $1 and $2 are lists of values, $3 is a list of pairs.
  const std::vector<std::string> queries = {
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND b IN ($2)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND b IN ($2) AND c IN (1, 3)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND c IN (2, 3)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND b >= 3 AND b < 8",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND b > 3 AND b <= 8 AND c IN (1, 2)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) AND a > 3 AND a <= 12",
    "SELECT a, b, c, v FROM $0 WHERE a = 3 AND b IN ($2)",
    "SELECT a, b, c, v FROM $0 WHERE (a, b) IN ($3)",
    "SELECT a, b, c, v FROM $0 WHERE (a, b) IN ($3) AND c IN (1, 3)",
    "SELECT a, b, c, v FROM $0 WHERE (a, c) IN ($3)",
    "SELECT DISTINCT a FROM $0 WHERE a IN ($1)",
    "SELECT DISTINCT a, b FROM $0 WHERE a IN ($1) AND b IN ($2)",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) ORDER BY a, b, c",
    "SELECT a, b, c, v FROM $0 WHERE a IN ($1) ORDER BY a DESC, b DESC, c DESC",
    "SELECT count(*), sum(v) FROM $0 WHERE a IN ($1)",
    "SELECT j.x, a, b, c, v FROM (VALUES $4) AS j(x) JOIN $0 t ON t.a = j.x",
    "SELECT j.x, j.y, a, b, c, v FROM (VALUES $3) AS j(x, y) JOIN $0 t ON t.a = j.x AND t.b = j.y",
  };

  auto check = [&](const std::string& step, int num_lists) {
    std::mt19937_64 rng(42);
    auto values = [&rng](int max, int count, const char* format) {
      std::set<int> chosen;
      for (int i = 0; i < count; ++i) {
        chosen.insert(RandomUniformInt(0, max, &rng));
      }
      std::string result;
      for (auto value : chosen) {
        result += (result.empty() ? "" : ", ") + Format(format, value);
      }
      return result;
    };
    for (int list = 0; list < num_lists; ++list) {
      // The first list has all values, so each split point is inside a value or next to one.
      const auto list_a = list == 0 ? "0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15"s
                                    : values(15, 2 + list * 2, "$0");
      const auto list_a_rows = list == 0 ? "(2), (3), (5), (6), (9), (12), (15)"s
                                         : values(15, 2 + list * 2, "($0)");
      const auto list_b = values(10, 5, "$0");
      std::string pairs = "(3, 4), (6, 1), (9, 1), (12, 9)";
      for (int i = 0; i < 4 * list; ++i) {
        pairs += Format(", ($0, $1)", RandomUniformInt(0, 15, &rng), RandomUniformInt(1, 9, &rng));
      }
      for (const auto& [c, definition] : tables) {
        const auto name = definition.substr(0, definition.find(' '));
        if (name == "colo_before" || name == "colo_after") {
          continue;
        }
        for (const auto& query : queries) {
          const auto pushed = Format(query, name, list_a, list_b, pairs, list_a_rows);
          const auto reference = Format(
              "WITH s AS MATERIALIZED (SELECT * FROM $0) $1", name,
              Format(query, "s", list_a, list_b, pairs, list_a_rows));
          ASSERT_OK(c->Execute("RESET yb_fetch_row_limit"));
          const auto expected = ASSERT_RESULT(fetch(*c, reference));
          const auto ordered = query.find("ORDER BY") != std::string::npos;
          for (int limit : {1, 2, 3, 7, 1024}) {
            ASSERT_OK(c->ExecuteFormat("SET yb_fetch_row_limit = $0", limit));
            const auto rows = ASSERT_RESULT(fetch(*c, pushed));
            ASSERT_EQ(ordered ? rows : sorted(rows), ordered ? expected : sorted(expected))
                << step << ", fetch row limit: " << limit << ", query: " << pushed;
          }
        }
      }
    }
  };

  const auto plan = ASSERT_RESULT(conn.FetchAllAsString(
      "EXPLAIN SELECT j.x, v FROM (VALUES (2), (3), (9)) AS j(x) JOIN asc_t t ON t.a = j.x"));
  ASSERT_STR_CONTAINS(plan, "YB Batched Nested Loop Join");
  ASSERT_NO_FATALS(check("Flushed", kNumLists));

  for (auto* c : {&conn, &colocated_conn}) {
    // Without the cost based optimizer, the planner takes a parallel sequential scan.
    ASSERT_OK(c->Execute("SET yb_enable_cbo = on"));
    ASSERT_OK(c->Execute("SET yb_test_force_parallel = prefer"));
    ASSERT_OK(c->Execute("SET yb_parallel_range_rows = 1"));
  }
  const auto parallel_plan = ASSERT_RESULT(conn.FetchAllAsString(
      "EXPLAIN SELECT a, b, c, v FROM asc_t WHERE a IN (2, 3, 6, 9)"));
  ASSERT_STR_CONTAINS(parallel_plan, "Parallel Index Scan");
  ASSERT_NO_FATALS(check("Parallel", /* num_lists= */ 1));
  for (auto* c : {&conn, &colocated_conn}) {
    ASSERT_OK(c->Execute("RESET yb_enable_cbo"));
    ASSERT_OK(c->Execute("RESET yb_test_force_parallel"));
    ASSERT_OK(c->Execute("RESET yb_parallel_range_rows"));
  }

  // Deleted and updated rows next to the split points, visible as this transaction's intents.
  for (auto* c : {&conn, &colocated_conn}) {
    ASSERT_OK(c->StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  }
  for (const auto& [c, definition] : tables) {
    const auto name = definition.substr(0, definition.find(' '));
    ASSERT_OK(c->ExecuteFormat("DELETE FROM $0 WHERE (a, b) IN ((3, 4), (6, 1), (8, 9))", name));
    ASSERT_OK(c->ExecuteFormat(
        "INSERT INTO $0 VALUES (3, 4, 9, 0), (5, 5, 5, 0), (6, 1, 0, 0), (9, 0, 0, 0)", name));
    ASSERT_OK(c->ExecuteFormat("UPDATE $0 SET v = -v WHERE a IN (3, 9, 12)", name));
  }
  ASSERT_NO_FATALS(check("In a transaction", kNumLists));
}

// A column_lists read whose tablets split between pages, in several rounds, so children that have
// served pages split again. With one row per key, pages end at a chunk boundary; with three, inside
// a chunk. Cursors stop at different rows, so children get positions on either side of a split.
TEST_F(PgTabletSplitTest, HashColumnListsReadAcrossSplit) {
  constexpr int kNumKeys = 500;
  constexpr int kNumCursors = 4;
  constexpr int kNumSplitRounds = 3;
  constexpr int kRowsPerCursorStep = 20;
  using Row = std::tuple<int32_t, int32_t>;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_push_hash_column_lists_to_docdb = true"));
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 10"));
  std::string in_list;
  for (int h = 1; h <= kNumKeys; ++h) {
    in_list += (h == 1 ? "" : ", ") + std::to_string(h);
  }

  for (const int rows_per_key : {1, 3}) {
    SCOPED_TRACE(Format("rows_per_key: $0", rows_per_key));
    const auto table = Format("t$0", rows_per_key);
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0(h INT, r INT, PRIMARY KEY((h) HASH, r ASC)) SPLIT INTO 1 TABLETS",
        table));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 SELECT h, r FROM generate_series(1, $1) h, generate_series(1, $2) r",
        table, kNumKeys, rows_per_key));
    ASSERT_OK(WaitForIntentsAppliedAndFlush());
    const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table));
    std::vector<Row> expected;
    for (int h = 1; h <= kNumKeys; ++h) {
      for (int r = 1; r <= rows_per_key; ++r) {
        expected.emplace_back(h, r);
      }
    }

    const auto select = Format("SELECT h, r FROM $0 WHERE h IN ($1)", table, in_list);
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    std::vector<std::vector<Row>> rows(kNumCursors);
    for (int i = 0; i < kNumCursors; ++i) {
      ASSERT_OK(conn.ExecuteFormat("DECLARE c$0 CURSOR FOR $1", i, select));
    }
    size_t num_tablets = 1;
    for (int round = 0; round < kNumSplitRounds; ++round) {
      SCOPED_TRACE(Format("round: $0", round));
      for (int i = 0; i < kNumCursors; ++i) {
        const auto fetched = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(
            Format("FETCH $0 FROM c$1", (i + 1) * kRowsPerCursorStep, i))));
        rows[i].insert(rows[i].end(), fetched.begin(), fetched.end());
      }
      // Split every tablet. A child can split only after its post-split compaction and after its
      // parent is deleted, so wait for both before the next round.
      std::vector<TabletId> parents;
      for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_id)) {
        parents.push_back(peer->tablet_id());
        ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), peer->tablet_id()));
      }
      num_tablets *= 2;
      ASSERT_OK(WaitForSplitCompletion(table_id, num_tablets));
      auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
      for (const auto& parent : parents) {
        ASSERT_OK(itest::WaitForTabletIsDeletedOrHidden(
            catalog_mgr, parent, MonoDelta::FromSeconds(30) * kTimeMultiplier));
      }
    }

    for (int i = 0; i < kNumCursors; ++i) {
      SCOPED_TRACE(Format("cursor: $0", i));
      const auto rest = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(
          Format("FETCH ALL FROM c$0", i))));
      auto& all = rows[i];
      all.insert(all.end(), rest.begin(), rest.end());
      std::sort(all.begin(), all.end());
      EXPECT_EQ(all, expected);
    }
    ASSERT_OK(conn.CommitTransaction());
  }
}

TEST_F(PgTabletSplitTest, SplitSequencesDataTable) {
  // Test that tablet splitting is blocked on system_postgres.sequences_data table
  auto conn = ASSERT_RESULT(Connect());
  // create a table with serial column which creates the
  // system_postgres.sequences_data table
  ASSERT_OK(conn.Execute("CREATE TABLE t(k SERIAL, v INT);"));
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  master::TableInfoPtr sequences_data_table = catalog_mgr->GetTableInfo(kPgSequencesDataTableId);
  // Attempt splits on "system_postgres.sequences_data" table and verify that it fails.
  for (const auto& tablet : ASSERT_RESULT(sequences_data_table->GetTablets())) {
    LOG(INFO) << "Splitting : " << sequences_data_table->name() << " Tablet :" << tablet->id();
    auto s = catalog_mgr->TEST_SplitTablet(tablet, true /* is_manual_split */);
    LOG(INFO) << s.ToString();
    EXPECT_TRUE(s.IsNotSupported());
    LOG(INFO) << "Split of sequences_data table failed as expected";
  }
}

TEST_F(PgTabletSplitTest, SplitKeyMatchesPartitionBound) {
  // The intent of the test is to check that splitting is not happening when middle split key
  // matches one of the bounds (it actually can match only lower bound). Placed the test at this
  // file as it's hard to create a table of such structure with the functionality inside
  // tablet-split-itest.cc.

  auto conn = ASSERT_RESULT(Connect());

  // Create a table with combined key; this allows to have a unique DocKey with the same HASH.
  // Setting table's partitioning explicitly to have one of bounds be specified for each tablet.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t(k1 INT, k2 INT, v TEXT, PRIMARY KEY (k1 HASH, k2 ASC))"
      "  SPLIT INTO 2 TABLETS"));

  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(2, peers.size());

  // Find tablet peer for upper half of hash codes.
  auto peer_it = std::find_if(peers.begin(), peers.end(),
      [](const tablet::TabletPeerPtr& peer){
    return !(peer->tablet_metadata()->partition()->partition_key_start().empty());
  });
  ASSERT_FALSE((peer_it == peers.end()));
  auto peer = *peer_it;

  int32_t kK1Value = 0;
  {
    LOG(INFO) << "Searching for k1 value that (kK1Value, k2) records should match lower bound of "
                 "the upper-half tablet...";

    const auto boundary_hash_code = peer->tablet_metadata()->partition()->GetKeyStartAsHashCode();
    std::string tmp;
    QLValuePB value;
    for (;; ++kK1Value) {
      tmp.clear();
      value.set_int32_value(kK1Value);
      AppendToKey(value, &tmp);
      const auto hash_code = YBPartition::HashColumnCompoundValue(tmp);

      if (hash_code == boundary_hash_code) {
        LOG(INFO) << "Found boundary value for k1: " << kK1Value;
        break;
      }
    }
  }

  // Make a special structure of records: it has the same HASH but different DocKey, thus from
  // tablet splitting perspective it should give middle split key that matches the partition bound.
  ASSERT_OK(conn.Execute(Format(
      "INSERT INTO t SELECT $0, i, i::text FROM generate_series(1, 200) as i", kK1Value)));

  ASSERT_OK(cluster_->FlushTablets());

  peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(2, peers.size());

  // Make sure SST files appear to be able to split.
  ASSERT_OK(WaitForAnySstFiles(cluster_.get(), peer->tablet_id()));

  // Have to make a low-level direct call of split middle key to verify an error.
  auto tablet = ASSERT_RESULT(peer->shared_tablet());
  auto result = tablet->GetSplitKeys(kDefaultNumSplitParts);
  ASSERT_NOK(result);
  ASSERT_EQ(
      tserver::TabletServerError(result.status()),
      tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL);
  ASSERT_NE(result.status().ToString().find("partition bounds"), std::string::npos);
}

// Tests for post split compaction with limit by size and upper bound.
// TODO(pscompact): add a test to check the impact of background compactions.
TEST_F(PgTabletSplitTest, PostSplitCompactionWithLimitedSize) {
  // Lower the limits and enabling packed rows explicitly to have a bit more predictable SST files.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  // Disable automatic compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();

  // Create custom RocksDB listener to analyze files in a compaction.
  struct Listener : public rocksdb::EventListener {
    using CompactedFiles = std::vector<uint64_t>;
    using CompactionJob  = std::vector<CompactedFiles>;

    void OnCompactionCompleted(rocksdb::DB* db, const rocksdb::CompactionJobInfo& ci) override {
      LOG(INFO) << "Compaction completed: db = " << db
                << ", job id = " << ci.job_id
                << ", reason = " << ci.compaction_reason
                << ", full = "   << ci.is_full_compaction
                << ", no-op = "  << ci.is_no_op_compaction
                << ", input files num = " << ci.input_files.size();
      EXPECT_EQ(ci.compaction_reason, rocksdb::CompactionReason::kPostSplitCompaction);
      if (ci.is_no_op_compaction) {
        EXPECT_TRUE(ci.input_files.empty());
      }
      CompactedFiles files;
      files.reserve(ci.input_files.size());
      for (const auto& name : ci.input_files) {
        uint64_t file_number = rocksdb::TableFileNameToNumber(name);
        EXPECT_GT(file_number, 0);
        files.push_back(file_number);
      }

      {
        std::lock_guard l(mutex);
        compactions_per_db[db].push_back(std::move(files));
      }
      compactions_done.CountDown();
    }

    std::unordered_map<rocksdb::DB*, CompactionJob> GetCompactions() {
      std::lock_guard l(mutex);
      return compactions_per_db;
    }

    std::mutex mutex;
    std::unordered_map<rocksdb::DB*, CompactionJob> compactions_per_db GUARDED_BY(mutex);

    // For each regular db we expect 4 post split compactions with files and 1 empty post split
    // compaction, which is triggered to signal the whole post split compaction is done (all its
    // iterations are done). For each intents db we expect 1 empty post split compaction as no
    // intents are expected but post split compaction is also triggered for intents db. And it is
    // expected two tablets ara going to post split compact.
    CountDownLatch compactions_done { 2 * (4 + 1 + 1) };
  } compactions_listener;

  // Patch tablet options inside tablet manager, will be applied to newly created tablets.
  for (size_t i = 0 ; i < NumTabletServers(); ++i) {
    ANNOTATE_IGNORE_WRITES_BEGIN();
    cluster_->GetTabletManager(i)->TEST_tablet_options()->listeners.push_back(
        std::shared_ptr<rocksdb::EventListener>(&compactions_listener, [](auto*){}));
    ANNOTATE_IGNORE_WRITES_END();
  }

  // Create a table and make a series of write followed by flushed to have several files.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  auto peers = ListTableActiveTabletPeers(cluster_.get(), table_id);
  ASSERT_EQ(1, peers.size());
  // The first and second files contain only new rows.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(1, 100) AS i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(4051, 5000) AS i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));

  // The third file contains several new rows and some of existing rows deleted.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(101, 150) AS i"));
  ASSERT_OK(conn.ExecuteFormat("DELETE FROM t WHERE v < 51"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(151, 2000) AS i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));

  // The forth file contains several new rows and updates.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(2001, 4000) AS i"));
  ASSERT_OK(conn.ExecuteFormat("UPDATE t SET v = -1 * k WHERE k < 101"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));

  // The fifth and sixth files contain several new rows.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(5001, 5100) AS i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(4001, 4050) AS i"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush(peers.front().get()));

  // The expectation at this point is that files #3 and #4 are the largest files and we're going
  // to pick the limit higher than max size of #1 + #2 and #5 + #6 but lower than sum of #3 + #4.
  // Such limit will allow to compact [#1, #2] into one file as well as [#5, #6] into a different
  // single file. The order of files in the collection is preserved and sorted in accordance with
  // with the record age, form the newest to oldest files.
  auto parent_tablet = peers.front()->shared_tablet_maybe_null();
  const auto parent_files = parent_tablet->regular_db()->GetLiveFilesMetaData();
  const auto input_limit  = ASSERT_RESULT([&parent_files]() -> Result<uint64_t> {
    SCHECK_EQ(6, parent_files.size(), IllegalState, "");
    const uint64_t max_size = parent_files[2].total_size + parent_files[3].total_size;
    const uint64_t min_size = std::max(parent_files[0].total_size + parent_files[1].total_size,
                                       parent_files[4].total_size + parent_files[5].total_size);
    SCHECK_LT(min_size + 1, max_size, IllegalState, "");
    return min_size + 1;
  }());
  LOG(INFO) << "Selecting input size limit to " << input_limit
            << " should allow to post split into 4 files.";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_post_split_compaction_input_size_threshold_bytes) = input_limit;

  // Fetch all rows and check result.
  auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>("SELECT * FROM t ORDER BY k ASC")));
  decltype(rows) expected_rows;
  expected_rows.reserve(5150);
  for (auto k = 51; k <= 5100; ++k) {
    expected_rows.emplace_back(k, (k > 100 ? k : -k));
  }
  ASSERT_EQ(rows, expected_rows);

  // Remember the id of the newest file.
  const auto parent_latest_file_id =
      parent_tablet->regular_db()->GetLiveFilesMetaData().front().name_id;

  // We want to pause post split compactions to write new data and get new files for children.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;

  // Split and check data is expected. Post split compaction is not yet done, it is paused.
  ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));
  rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>("SELECT * FROM t ORDER BY k ASC")));
  ASSERT_EQ(rows, expected_rows);

  // Write data which will be hosted in children as a new files. Remember the file number.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT i, i FROM generate_series(5101, 5200) AS i"));
  peers = ListTableActiveTabletPeers(cluster_.get(), table_id);
  ASSERT_EQ(2, peers.size());
  uint64_t child_latest_file_id = 0;
  for (const auto& peer : peers) {
    auto tablet = peer->shared_tablet_maybe_null();
    ASSERT_OK(WaitForIntentsAppliedAndFlush(peer.get()));

    // Sometime even sync flush is ended a bit earlier the version storage sees a new file. The
    // latest insert statement must generate a new file for each child, so let's wait for it.
    uint64_t latest_file_id = tablet->regular_db()->GetLiveFilesMetaData().front().name_id;
    ASSERT_GT(latest_file_id, parent_latest_file_id);
    if (child_latest_file_id == 0) {
      child_latest_file_id = latest_file_id;
      continue;
    }

    // Both children should have the same id for the newest file.
    ASSERT_EQ(latest_file_id, child_latest_file_id);
  }

  // Update expected data to reflect new rows.
  for (auto k = 5101; k <= 5200; ++k) {
    expected_rows.emplace_back(k, k);
  }

  // Resume post split compaction and wait for completion.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  ASSERT_OK(WaitForPeersPostSplitCompacted(
      cluster_.get(), { peers.front()->tablet_id(), peers.back()->tablet_id() }));

  // WaitForPeersPostSplitCompacted() is waiting on tablet's meta `rocksdb_parent_data_compacted`,
  // which is updated only when regular db instances are compacted as we are not so interested in
  // intents db compactions. That's why the waiting loop can finish when the latest intents db
  // post split compaction is still running or not yet started. But in this test we are going to
  // track all compaction jobs, that's why let's wait for all expected compactions are done.
  compactions_listener.compactions_done.WaitFor(15s * kTimeMultiplier);

  // Analyze compactions. The order is preserved.
  // 1) We expected 4 instances (1 regular db and 1 intents db per child).
  auto compactions_per_db = compactions_listener.GetCompactions();
  ASSERT_EQ(4, compactions_per_db.size());
  for (const auto& jobs : compactions_per_db) {
    // 2) We expect at least one job.
    ASSERT_FALSE(jobs.second.empty());
    // Get type of DB.
    bool is_intents =
        (jobs.first == ASSERT_RESULT(peers.front()->shared_tablet())->intents_db() ||
         jobs.first == ASSERT_RESULT(peers.back()->shared_tablet())->intents_db());
    // 3) For intents we expect one empty job.
    if (is_intents) {
      ASSERT_EQ(1, jobs.second.size());
      ASSERT_TRUE(jobs.second.front().empty());
      continue;
    }
    // 4) For each regular db we expect 5 compaction jobs.
    ASSERT_EQ(5, jobs.second.size());
    // 5) First job should compact 2 oldest parent files.
    ASSERT_EQ(2, jobs.second[0].size());
    ASSERT_EQ(parent_files[5].name_id, jobs.second[0][0]);
    ASSERT_EQ(parent_files[4].name_id, jobs.second[0][1]);
    // 6) Second job should compact third oldest parent file.
    ASSERT_EQ(1, jobs.second[1].size());
    ASSERT_EQ(parent_files[3].name_id, jobs.second[1][0]);
    // 7) Third job should compact forth oldest parent file.
    ASSERT_EQ(1, jobs.second[2].size());
    ASSERT_EQ(parent_files[2].name_id, jobs.second[2][0]);
    // 8) Forth job should compact 2 newest parent files.
    ASSERT_EQ(2, jobs.second[3].size());
    ASSERT_EQ(parent_files[1].name_id, jobs.second[3][0]);
    ASSERT_EQ(parent_files[0].name_id, jobs.second[3][1]);
    // 9) Firth job should is empty job indicating post split compaction is done.
    ASSERT_TRUE(jobs.second[4].empty());
  }

  // Check the number of files for each child is expected and the order of files should be
  // preserved, where file with newer data but with smaller number should still be sorted to the
  // front of the collection.
  for (const auto& peer : peers) {
    const auto files = ASSERT_RESULT(peer->shared_tablet())->regular_db()->GetLiveFilesMetaData();
    ASSERT_EQ(5, files.size());
    for (size_t n = 0; n < files.size(); ++n) {
      if (n == 0) {
        ASSERT_EQ(child_latest_file_id, files[n].name_id);
      } else {
        ASSERT_LT(child_latest_file_id, files[n].name_id);
      }
    }
  }

  // Make sure we still have the expected data.
  rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>("SELECT * FROM t ORDER BY k ASC")));
  ASSERT_EQ(rows, expected_rows);
}

TEST_F(PgTabletSplitTest, TestMetaCacheLookupsPostSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  auto conn = ASSERT_RESULT(Connect());
  const auto table_name = "foo";
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0(k INT, v INT) SPLIT INTO 1 TABLETS;", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(1, 10000), 0;", table_name));
  ASSERT_OK(cluster_->FlushTablets());

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table_name));
  auto tablets = ListTabletIdsForTable(cluster_.get(), table_id);
  ASSERT_EQ(tablets.size(), 1);
  auto parent_tablet_id = *tablets.begin();

  ASSERT_OK(WaitForAnySstFiles(cluster_.get(), parent_tablet_id));

  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id));

  // The below resets the partition map and registers child tablets. The first child tablet is
  // registered against an empty partition start key.
  auto table = ASSERT_RESULT(client_->OpenTable(table_id));
  table->MarkPartitionsAsStale();
  auto remote_child = ASSERT_RESULT(LookupTabletByKey(table, ""));
  ASSERT_NE(remote_child->tablet_id(), parent_tablet_id);
  // LookupTabletById should still return the split parent location info, and shouldn't overwrite
  // entries in the partition map.
  auto remote_parent = ASSERT_RESULT(LookupTabletById(parent_tablet_id, table, UseCache::kFalse));
  ASSERT_EQ(remote_parent->tablet_id(), parent_tablet_id);
  // Execute another LookupTabletByKey to confirm the the above LookupTabletById didn't overwrite
  // the partition map cache.
  remote_child = ASSERT_RESULT(LookupTabletByKey(table, ""));
  ASSERT_NE(remote_child->tablet_id(), parent_tablet_id);
}

class PgManyTabletsSelect : public PgTabletSplitTest {
 protected:
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_select_parallelism) = 20;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = 1_MB;

    PgTabletSplitTest::SetUp();
  }
};

TEST_F(PgManyTabletsSelect, AnalyzeTableWithLargeRows) {
  const auto table_name = "big_table";
  const auto rows = 1000;
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0(wide TEXT) SPLIT INTO $1 TABLETS",
      table_name, FLAGS_ysql_select_parallelism));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT repeat('a', 1100) FROM generate_series(1, $1)", table_name, rows));
  // 1100 bytes per row * 1000 rows ~= 1.1 MB total size.

  ASSERT_OK(conn.ExecuteFormat("SET yb_fetch_row_limit = 0"));

  auto explain_json = ASSERT_RESULT(conn.FetchRow<JsonDocument>(Format(
      "EXPLAIN (ANALYZE, DIST, FORMAT JSON) SELECT * FROM $0 WHERE wide = wide", table_name)));
  LOG(INFO) << "Explain output: " << ASSERT_RESULT(explain_json.Root().ToString());
  // The response is too large to fit in one request (RPC_MAX_SIZE_LIMIT), so it is split into two
  ASSERT_EQ(ASSERT_RESULT(explain_json.Root()[0]["Storage Read Requests"].GetDouble()), 2);
  ASSERT_EQ(ASSERT_RESULT(explain_json.Root()[0]["Plan"]["Actual Rows"].GetDouble()), rows);
}

class PgPartitioningVersionTest :
    public PgTabletSplitTest,
    public testing::WithParamInterface<uint32_t> {
 protected:
  using PartitionBounds = std::pair<std::string, std::string>;

  Status SplitTableWithSingleTablet(
      const std::string& table_name, uint32_t expected_partitioning_version) {
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table_name));
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(1, peers.size(), IllegalState,
              Format("Expected to have 1 peer only, got {0}", peers.size()));

    auto peer = peers.front();
    auto tablet = VERIFY_RESULT(peer->shared_tablet());
    auto partitioning_version = tablet->schema()->table_properties().partitioning_version();
    SCHECK_EQ(expected_partitioning_version, partitioning_version, IllegalState,
              Format("Unexpected partitioning version {0} vs {1}",
                     expected_partitioning_version, partitioning_version));

    // Make sure SST files appear to be able to split
    RETURN_NOT_OK(WaitForAnySstFiles(cluster_.get(), peer->tablet_id()));
    return InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), peer->tablet_id());
  }

  Result<TabletRecordsInfo> GetTabletRecordsInfo(
      const std::vector<tablet::TabletPeerPtr>& peers) {
    TabletRecordsInfo result;
    for (const auto& peer : peers) {
      auto tablet = peer->shared_tablet_maybe_null();
      if (!tablet) {
        continue;
      }
      auto db = tablet->doc_db();
      ssize_t num_records = 0;
      rocksdb::ReadOptions read_opts;
      read_opts.query_id = rocksdb::kDefaultQueryId;
      docdb::BoundedRocksDbIterator it(db.regular, read_opts, db.key_bounds);
      for (it.SeekToFirst(); VERIFY_RESULT(it.CheckedValid()); it.Next(), ++num_records) {}
      result.emplace(peer->tablet_id(), std::make_tuple(*db.key_bounds, num_records));
    }
    return result;
  }

  Result<TabletRecordsInfo> DiffTabletRecordsInfo(
        const TabletRecordsInfo& a, const TabletRecordsInfo& b) {
    TabletRecordsInfo result;
    for (const auto& info : b) {
      auto it = a.find(info.first);
      if (it == a.end()) {
        result.insert(info);
      } else {
        SCHECK_EQ(std::get<0>(it->second).lower, std::get<0>(info.second).lower,
                  IllegalState, "Lower bound must match");
        SCHECK_EQ(std::get<0>(it->second).upper, std::get<0>(info.second).upper,
                  IllegalState, "Upper bound must match");
        auto diff = std::get<1>(it->second) - std::get<1>(info.second);
        if (diff != 0) {
          result.emplace(it->first, std::make_tuple(std::get<0>(it->second), diff));
        }
      }
    }
    return result;
  }

  std::vector<PartitionBounds> PrepareRangePartitions(
      const std::vector<std::vector<std::string>>& range_components) {
    static const std::string kDocKeyFormat = "DocKey([], [$0])";
    static const std::string empty_key = Format(kDocKeyFormat, "");

    // Helper method to generate a single partition key
    static const auto gen_key = [](const std::vector<std::string>& components) {
      std::stringstream ss;
      for (const auto& comp : components) {
        if (ss.tellp()) {
          ss << ", ";
        }
        ss << comp;
      }
      return Format(kDocKeyFormat, ss.str());
    };

    const size_t num_partitions = range_components.size();
    std::vector<PartitionBounds> partitions;
    partitions.reserve(num_partitions + 1);
    for (size_t n = 0; n <= num_partitions; ++n) {
      if (n == 0) {
        partitions.emplace_back(empty_key, gen_key(range_components[n]));
      } else if (n == num_partitions) {
        partitions.emplace_back(gen_key(range_components[n - 1]), empty_key);
      } else {
        partitions.emplace_back(gen_key(range_components[n - 1]), gen_key(range_components[n]));
      }
    }
    return partitions;
  }

  Status ValidatePartitionsStructure(
      const std::string& table_name,
      const size_t expected_num_tablets,
      const std::vector<std::vector<std::string>>& range_partitions) {
    // Validate range components are aligned
    SCHECK(range_partitions.size() > 0, IllegalState, "Range partitions must be specified.");
    const size_t num_range_components = range_partitions[0].size();
    for (size_t n = 1; n < range_partitions.size(); ++n) {
      SCHECK_EQ(num_range_components, range_partitions[n].size(), IllegalState,
                Format("All range components must have the same size: $0 vs $1 at $2",
                       num_range_components, range_partitions[n].size(), n));
    }
    SCHECK(num_range_components > 0, IllegalState, "Range components must be specified.");

    const auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table_name));
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(expected_num_tablets, peers.size(), IllegalState,
              Format("Unexpected number of tablets: $0", peers.size()));

    // Get table partitions
    std::unordered_map<std::string, PartitionBounds> table_partitions;
    for (auto peer : peers) {
      // Make sure range partitioning is used.
      auto tablet = peer->shared_tablet_maybe_null();
      if (!tablet) {
        continue;
      }
      const auto meta = tablet->metadata();
      SCHECK(meta->partition_schema()->IsRangePartitioning(), IllegalState,
             "Range partitioning is expected.");

      // Decode partition bounds and validate bounds has expected structure.
      dockv::DocKey start;
      RETURN_NOT_OK(start.DecodeFrom(meta->partition()->partition_key_start(),
                                     dockv::DocKeyPart::kWholeDocKey, dockv::AllowSpecial::kTrue));
      if (!start.empty()) {
        SCHECK_EQ(num_range_components, start.range_group().size(), IllegalState,
                  Format("Unexpected number of range components: $0", start.range_group().size()));
      }
      dockv::DocKey end;
      RETURN_NOT_OK(end.DecodeFrom(meta->partition()->partition_key_end(),
                                  dockv::DocKeyPart::kWholeDocKey, dockv::AllowSpecial::kTrue));
      if (!end.empty()) {
        SCHECK_EQ(num_range_components, end.range_group().size(), IllegalState,
                  Format("Unexpected number of range components: $0", end.range_group().size()));
      }

      table_partitions[start.ToString()] = { start.ToString(), end.ToString() };
    }

    // Test table partitions match specified partitions
    const auto split_partitions = PrepareRangePartitions(range_partitions);
    SCHECK_EQ(table_partitions.size(), split_partitions.size(), IllegalState,
              Format("Unexpected number of partitions: $0", table_partitions.size()));
    for (const auto& sp : split_partitions) {
      const auto it = table_partitions.find(sp.first);
      SCHECK(it != table_partitions.end(), IllegalState,
             Format("Partition not found: $0", sp.first));
      SCHECK_EQ(it->second.first, sp.first, IllegalState, "Partitions start does not match");
      SCHECK_EQ(it->second.second, sp.second, IllegalState, "Partitions start does not match");
    }
    return Status::OK();
  }
};

// TODO (tsplit): a test for automatic splitting of index table will be added in context of #12189;
// as of now, it is ok to keep only one test as manual and automatic splitting use the same
// execution path in context of table/tablet validation.
TEST_P(PgPartitioningVersionTest, ManualSplit) {
  const auto expected_partitioning_version = GetParam();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_partitioning_version) = expected_partitioning_version;

  constexpr auto kNumRows = 1000;
  constexpr auto kTableName = "t1";
  constexpr auto kIdx1Name = "idx1";
  constexpr auto kIdx2Name = "idx2";

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(Format("CREATE TABLE $0(k INT PRIMARY KEY, v TEXT)", kTableName)));
  ASSERT_OK(conn.Execute(Format("CREATE INDEX $0 on $1(v ASC)", kIdx1Name, kTableName)));
  ASSERT_OK(conn.Execute(Format("CREATE INDEX $0 on $1(v HASH)", kIdx2Name, kTableName)));

  ASSERT_OK(conn.Execute(Format(
      "INSERT INTO $0 SELECT i, i::text FROM (SELECT generate_series(1, $1) i) t2",
      kTableName, kNumRows)));

  ASSERT_OK(cluster_->FlushTablets());
  ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, kTableName)));

  // Try split range partitioned index table
  {
    auto table_id = ASSERT_RESULT(GetTableIDFromTableName(kIdx1Name));
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    ASSERT_EQ(1, peers.size());

    auto peer = peers.front();
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    auto partitioning_version = tablet->schema()->table_properties().partitioning_version();
    ASSERT_EQ(partitioning_version, expected_partitioning_version);

    // Make sure SST files appear to be able to split
    ASSERT_OK(WaitForAnySstFiles(peer));

    auto status = InvokeSplitTabletRpc(cluster_.get(), peer->tablet_id());
    if (partitioning_version == 0) {
      // Index tablet split is not supported for old index tables with range partitioning
      ASSERT_EQ(status.IsNotSupported(), true) << "Unexpected status: " << status.ToString();
    } else {
      ASSERT_OK(status);
      ASSERT_OK(WaitForSplitCompletion(table_id));

      ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, kTableName)));
    }
  }

  // Try split hash partitioned index table, it does not depend on a partition key version
  {
    ASSERT_OK(SplitTableWithSingleTablet(kIdx2Name, expected_partitioning_version));
    ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, kTableName)));
  }

  // Try split non-index tablet, it does not depend on a partition key version
  {
    ASSERT_OK(SplitTableWithSingleTablet(kTableName, expected_partitioning_version));
    ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, kTableName)));
  }
}

TEST_P(PgPartitioningVersionTest, IndexRowsPersistenceAfterManualSplit) {
  // The purpose of the test is to verify operations are forwarded to the correct tablets based on
  // partition_key when it contains NULLs in user columns.
  const auto expected_partitioning_version = GetParam();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_partitioning_version) = expected_partitioning_version;
  if (expected_partitioning_version == 0) {
    // Allow tablet splitting even for partitioning_version == 0
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_partitioning_version_validation) = true;
  }

  constexpr auto kNumRows = 1000;
  auto conn = ASSERT_RESULT(Connect());

  for (const auto& idx_type : { "", "UNIQUE" }) {
    for (const auto& sort_order : { "ASC", "DESC" }) {
      // Create table and index.
      const std::string table_name = ToLowerCase(Format("table_$0_$1idx", sort_order, idx_type));
      const std::string index_name = ToLowerCase(Format("index_$0_$1idx", sort_order, idx_type));
      ASSERT_OK(conn.Execute(Format(
          "CREATE TABLE $0(k INT, i0 INT, t0 TEXT, t1 TEXT, PRIMARY KEY(k ASC))",
          table_name)));
      ASSERT_OK(conn.Execute(Format(
          "CREATE $0 INDEX $1 on $2(t0 $3, t1 $3, i0 $3)",
          idx_type, index_name, table_name, sort_order)));

      ASSERT_OK(conn.Execute(Format(
        "INSERT INTO $0 SELECT i, i, i::text, i::text FROM (SELECT generate_series(1, $1) i) t2",
        table_name, kNumRows)));

      // Check rows count.
      ASSERT_OK(cluster_->FlushTablets());
      ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));

      // Get index table id and check partitioning_version.
      const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(index_name));
      auto tablets = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
      ASSERT_EQ(1, tablets.size());
      auto parent_peer = tablets.front();
      auto tablet = ASSERT_RESULT(parent_peer->shared_tablet());
      const auto partitioning_version = tablet->schema()->table_properties().partitioning_version();
      ASSERT_EQ(partitioning_version, expected_partitioning_version);

      // Make sure SST files appear to be able to split
      ASSERT_OK(WaitForAnySstFiles(parent_peer));

      // Keep split key to check future writes are done to the correct tablet for unique index idx1.
      const auto split_keys = ASSERT_RESULT(tablet->GetSplitKeys(kDefaultNumSplitParts));
      const auto& encoded_split_key = split_keys.encoded_keys.front();
      ASSERT_TRUE(tablet->metadata()->partition_schema()->IsRangePartitioning());
      dockv::SubDocKey split_key;
      ASSERT_OK(split_key.FullyDecodeFrom(encoded_split_key, dockv::HybridTimeRequired::kFalse));
      LOG(INFO) << "Split key: " << AsString(split_key);

      // Split index table.
      ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
          cluster_.get(), parent_peer->tablet_id()));
      ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));

      // Keep current numbers of records persisted in tablets for further analyses.
      const auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
      const auto peers_info = ASSERT_RESULT(GetTabletRecordsInfo(peers));

      // Simulate leading nulls for the index table
      ASSERT_OK(conn.Execute(
          Format("INSERT INTO $0 VALUES($1, $1, $2, $2)",
                 table_name, kNumRows + 1, "NULL")));
      ASSERT_OK(conn.Execute(
          Format("INSERT INTO $0 VALUES($1, $1, $2, $3)",
                 table_name, kNumRows + 2, "NULL", "'T'")));

      // Validate insert operation is forwarded correctly (assuming NULL LAST approach is used):
      // - for partitioning_version > 0:
      //   - for ASC ordering: all the records should be persisted in the second tablet
      //     with partition [split_key, <end>);
      //   - for DESC ordering: all the records should be persisted in the first tablet
      //     with partition [<begin>, split_key);
      // - for partitioning_version == 0:
      //   - for ASC ordering: operation is lost, no diff in peers_info;
      //   - for DESC ordering: all the records should be persisted in the first tablet
      //     with partition [<begin>, split_key).
      ASSERT_OK(SetEnableIndexScan(&conn, false));
      const auto count_off = ASSERT_RESULT(FetchTableRowsCount(&conn, table_name));
      ASSERT_EQ(kNumRows + 2, count_off);

      ASSERT_OK(SetEnableIndexScan(&conn, true));
      const auto count_on = ASSERT_RESULT(FetchTableRowsCount(&conn, table_name, "i0 > 0"));
      const auto tablet_records_info = ASSERT_RESULT(GetTabletRecordsInfo(peers));
      const auto diff = ASSERT_RESULT(DiffTabletRecordsInfo(tablet_records_info, peers_info));

      const bool is_asc_ordering = ToLowerCase(sort_order) == "asc";
      if (partitioning_version == 0 && is_asc_ordering) {
        ASSERT_EQ(diff.size(), 0); // Having diff.size() == 0 means the records are not written!
        ASSERT_EQ(kNumRows, count_on);
        return;
      }

      ASSERT_EQ(diff.size(), 1);
      ASSERT_EQ(kNumRows + 2, count_on);

      bool is_within_bounds = std::get</* key_bounds */ 0>(
          diff.begin()->second).IsWithinBounds(Slice(encoded_split_key));
      const bool is_correctly_forwarded = is_asc_ordering ? is_within_bounds : !is_within_bounds;
      ASSERT_TRUE(is_correctly_forwarded) <<
          "Insert operation with values matching partitions bound is forwarded incorrectly!";
    }
  }
}

TEST_P(PgPartitioningVersionTest, UniqueIndexRowsPersistenceAfterManualSplit) {
  // The purpose of the test is to verify operations are forwarded to the correct tablets based on
  // partition_key, where `ybuniqueidxkeysuffix` value is set to null.
  const auto expected_partitioning_version = GetParam();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_partitioning_version) = expected_partitioning_version;
  if (expected_partitioning_version == 0) {
    // Allow tablet splitting even for partitioning_version == 0
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_partitioning_version_validation) = true;
  }

  constexpr auto kNumRows = 1000;
  auto conn = ASSERT_RESULT(Connect());

  for (const auto& sort_order : { "ASC", "DESC" }) {
    // Create table and index.
    const std::string table_name = ToLowerCase(Format("table_$0", sort_order));
    const std::string index_name = ToLowerCase(Format("index_$0", sort_order));

    ASSERT_OK(conn.Execute(
        Format("CREATE TABLE $0(k INT, i0 INT, t0 TEXT, PRIMARY KEY(k ASC))", table_name)));
    ASSERT_OK(conn.Execute(
        Format("CREATE UNIQUE INDEX $0 on $1(t0 $2, i0 $2)", index_name, table_name, sort_order)));

    ASSERT_OK(conn.Execute(Format(
        "INSERT INTO $0 SELECT i, i, i::text FROM (SELECT generate_series(1, $1) i) t2",
        table_name, kNumRows)));

    ASSERT_OK(cluster_->FlushTablets());
    ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));

    auto table_id = ASSERT_RESULT(GetTableIDFromTableName(index_name));
    auto tablets = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    ASSERT_EQ(1, tablets.size());

    auto parent_peer = tablets.front();
    auto tablet = ASSERT_RESULT(parent_peer->shared_tablet());
    auto partitioning_version = tablet->schema()->table_properties().partitioning_version();
    ASSERT_EQ(partitioning_version, expected_partitioning_version);

    // Make sure SST files appear to be able to split
    ASSERT_OK(WaitForAnySstFiles(parent_peer));

    // Keep split key to check future writes are done to the correct tablet for unique index idx1.
    const auto split_keys = ASSERT_RESULT(tablet->GetSplitKeys(kDefaultNumSplitParts));
    const auto& encoded_split_key = split_keys.encoded_keys.front();
    ASSERT_TRUE(tablet->metadata()->partition_schema()->IsRangePartitioning());
    dockv::SubDocKey split_key;
    ASSERT_OK(split_key.FullyDecodeFrom(encoded_split_key, dockv::HybridTimeRequired::kFalse));
    LOG(INFO) << "Split key: " << AsString(split_key);

    // Extract and keep split key values for unique index idx1.
    ASSERT_EQ(split_key.doc_key().range_group().size(), 3);
    ASSERT_TRUE(split_key.doc_key().range_group().at(0).IsString());
    ASSERT_TRUE(split_key.doc_key().range_group().at(1).IsInt32());
    const std::string idx1_t0 = split_key.doc_key().range_group().at(0).GetString();
    const auto idx1_i0 = split_key.doc_key().range_group().at(1).GetInt32();
    LOG(INFO) << "Split key values: t0 = \"" << idx1_t0 << "\", i0 = " << idx1_i0;

    // Split unique index table (idx1).
    ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
        cluster_.get(), parent_peer->tablet_id()));
    ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));

    // Turn compaction off to make all subsequent deletes are kept in regular db.
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    ASSERT_OK(DisableCompaction(&peers));

    // Delete all rows to make the table empty to be able to insert unique values and analyze where.
    // the row is being forwarded.
    ASSERT_OK(conn.Execute(Format("DELETE FROM $0 WHERE k > 0", table_name)));
    ASSERT_EQ(0, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));
    ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_id));

    // Keep current numbers of records persisted in tablets for further analyses.
    auto peers_info = ASSERT_RESULT(GetTabletRecordsInfo(peers));

    // Insert values that match the partition bound.
    ASSERT_OK(conn.Execute(Format(
        "INSERT INTO $0 VALUES($1, $1, $2)", table_name, idx1_i0, idx1_t0)));
    ASSERT_EQ(1, ASSERT_RESULT(FetchTableRowsCount(&conn, table_name)));
    ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_id));

    // Validate insert operation is forwarded correctly (assuming NULL LAST approach is used):
    // - for partitioning_version > 0 all records should be persisted in the second tablet
    //   with partition [split_key, <end>);
    // - for partitioning_version == 0 operation is lost, no diff in peers_info.
    const auto tablet_records_info = ASSERT_RESULT(GetTabletRecordsInfo(peers));
    const auto diff = ASSERT_RESULT(DiffTabletRecordsInfo(tablet_records_info, peers_info));
    if (partitioning_version == 0) {
      ASSERT_EQ(diff.size(), 0); // Having diff.size() == 0 means the records are not written!
      return;
    }

    ASSERT_EQ(diff.size(), 1);
    const auto records_diff = std::get</* records diff */ 1>(diff.begin()->second);
    const auto expected_records_diff =
        ANNOTATE_UNPROTECTED_READ(FLAGS_ysql_enable_packed_row) ? 1 : 2;
    ASSERT_EQ(records_diff, expected_records_diff);
    bool is_correctly_forwarded =
        std::get</* key_bounds */ 0>(diff.begin()->second).IsWithinBounds(Slice(encoded_split_key));
    ASSERT_TRUE(is_correctly_forwarded) <<
        "Insert operation with values matching partitions bound is forwarded incorrectly!";
  }
}

TEST_P(PgPartitioningVersionTest, SplitAt) {
  const auto expected_partitioning_version = GetParam();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_partitioning_version) = expected_partitioning_version;

  constexpr auto kNumRows = 1000;

  using PartitionsKeys = std::vector<std::vector<std::string>>;
  static constexpr auto adjust_partitions =
      [](const uint32_t partitioning_version, PartitionsKeys partitions) -> PartitionsKeys {
    for (auto& part : partitions) {
      if (partitioning_version) {
        // Starting from partitioning version == 1, a range group of partition, created with
        // split at statement, will contain a `-Inf` (a.k.a `kLowest` a.k.a 0x00) value for
        // `ybuniqueidxkeysuffix` or `ybidxbasectid`.
        part.push_back("-Inf");
      }
    }
    return partitions;
  };

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(Format(
      "CREATE TABLE t1(k INT, v TEXT, PRIMARY KEY (k ASC)) SPLIT AT VALUES ((500))")));
  ASSERT_OK(conn.Execute(
      "CREATE INDEX idx1 on t1(v ASC) SPLIT AT VALUES (('301'), ('601'))"));
  ASSERT_OK(conn.Execute(
      "CREATE UNIQUE INDEX idx2 on t1(v DESC) SPLIT AT VALUES(('800'), ('600'), ('400'))"));

  ASSERT_OK(conn.Execute(Format(
      "INSERT INTO t1 SELECT i, i::text FROM (SELECT generate_series(1, $0) i) t2", kNumRows)));

  ASSERT_OK(cluster_->FlushTablets());
  ASSERT_EQ(kNumRows, ASSERT_RESULT(FetchTableRowsCount(&conn, "t1")));

  // Regular tables range partitioning does not depend on the partitioning version
  ASSERT_OK(ValidatePartitionsStructure("t1", 2, {{"500"}}));

  // Index tables range partitioning depend on the partitioning version
  ASSERT_OK(ValidatePartitionsStructure(
      "idx1", 3,
      adjust_partitions(expected_partitioning_version, {{"\"301\""}, {"\"601\""}})));
  ASSERT_OK(ValidatePartitionsStructure(
      "idx2", 4,
      adjust_partitions(expected_partitioning_version, {{"\"800\""}, {"\"600\""}, {"\"400\""}})));
}

class PgRangePartitionedTableSplitTest : public PgTabletSplitTest {
 protected:
  Status CreateTable(
      PGConn* conn, const std::string& table_name, size_t rows_number,
      std::string split_statement = std::string()) {
    RETURN_NOT_OK(conn->Execute(Format("DROP TABLE IF EXISTS $0", table_name)));

    RETURN_NOT_OK(conn->Execute(Format(
       "CREATE TABLE $0(k INT GENERATED ALWAYS AS IDENTITY, v INT, PRIMARY KEY (k ASC)) $1",
       table_name, split_statement)));

    RETURN_NOT_OK(conn->Execute(Format(
        "INSERT INTO $0(v) SELECT i FROM generate_series(1, $1) as i",
        table_name, rows_number)));

    return cluster_->FlushTablets();
  }

  static std::vector<int32_t> PrepareSelectResult(int lower_bound, int upper_bound) {
    std::vector<int32_t> result;
    if (lower_bound < upper_bound) {
      for (auto n = lower_bound + 1; n < upper_bound; ++n) {
        result.push_back(n);
      }
    } else {
      for (auto n = upper_bound - 1; n > lower_bound; --n) {
        result.push_back(n);
      }
    }
    return result;
  }
};

TEST_F(PgRangePartitionedTableSplitTest, SelectMinMaxAfterSplit) {
  constexpr auto kNumRows = 4000;
  constexpr auto kNumSplits = 3;
  const auto table_name = "t";

  auto conn = ASSERT_RESULT(Connect());

  for (const auto& column : {"k", "v"} ) {
    for (const auto& aggregate : { "min", "max" }) {
      ASSERT_OK(CreateTable(&conn, table_name, kNumRows));
      ASSERT_OK(DoLastTabletSplitForTableWithSingleTablet(table_name, kNumSplits));

      const bool is_min = ToLowerCase(aggregate) == "min";
      const auto expected = is_min ? 1 : kNumRows;

      // Executing in a loop to check the result after possible cache update.
      for ([[maybe_unused]] auto _ : Range(5)) {
        const auto query = Format(
            "SELECT $0($1) FROM $2", aggregate, column, table_name);
        LOG(INFO) << "Query: " << query;
        ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(query)), expected);
      }
    }
  }
}

TEST_F(PgRangePartitionedTableSplitTest, SelectRangeAfterManualSplit) {
  constexpr auto kNumRows = 4000;
  constexpr auto kNumSplits = 3;
  const auto table_name = "t";

  auto conn = ASSERT_RESULT(Connect());

  for (const auto& column : {"k", "v"} ) {
    for (const auto& sort_order : { "ASC", "DESC" }) {
      ASSERT_OK(CreateTable(&conn, table_name, kNumRows));
      ASSERT_OK(DoLastTabletSplitForTableWithSingleTablet(table_name, kNumSplits));

      const bool is_asc_ordering = ToLowerCase(sort_order) == "asc";
      const auto lower_bound = is_asc_ordering ? 1 : kNumRows;
      const auto upper_bound = is_asc_ordering ? kNumRows : 1;
      const auto expected_values = PrepareSelectResult(lower_bound, upper_bound);

      // Executing in a loop to check the result after possible cache update.
      for ([[maybe_unused]] auto _ : Range(5)) {
        const auto query = Format(
            "SELECT $0 FROM $1 WHERE $0 > $2 and $0 < $3 ORDER BY $0 $4",
            column, table_name, lower_bound, upper_bound, sort_order);
        LOG(INFO) << "Query: " << query;
        ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>(query)), expected_values);
      }
    }
  }
}

TEST_F(PgRangePartitionedTableSplitTest, SelectMiddleRangeAfterManualSplit) {
  // The intent of the test is to select a range that covers only a middle tablet, and to make sure
  // we get the expected result when middle tablet has been split.
  constexpr size_t kNumRows = 4000;
  constexpr size_t kMiddlePoint = kNumRows / 3;
  const auto table_name = "t";
  const auto split_clause = Format("SPLIT AT VALUES(($0), ($1))", kMiddlePoint, 2 * kMiddlePoint);

  auto conn = ASSERT_RESULT(Connect());

  for (const auto& column : {"k", "v"} ) {
    for (const auto& sort_order : { "ASC", "DESC" }) {
      ASSERT_OK(CreateTable(&conn, table_name, kNumRows, split_clause));

      const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table_name));
      const auto table = ASSERT_RESULT(catalog_manager())->GetTableInfo(table_id);
      const auto tablets = ASSERT_RESULT(GetTabletsByPartitionKey(table));
      ASSERT_EQ(tablets.size(), 3);

      // Extract middle tablet bounds.
      const auto parse_partition_key = [](const std::string& key) -> Result<int> {
        dockv::SubDocKey doc_key;
        RETURN_NOT_OK(doc_key.FullyDecodeFrom(key, dockv::HybridTimeRequired::kFalse));
        SCHECK_EQ(doc_key.doc_key().range_group().size(), 1, IllegalState, "");
        SCHECK_EQ(doc_key.doc_key().range_group().at(0).IsInt32(), true, IllegalState, "");
        return doc_key.doc_key().range_group().at(0).GetInt32();
      };
      int partition_start = 0;
      int partition_end = 0;

      // Wrapping into a block to unlock tablet after parsing is done.
      {
        const auto middle_tablet = (++tablets.begin())->second;
        const auto partition = middle_tablet->LockForRead()->pb.partition();
        ASSERT_TRUE(partition.has_partition_key_start());
        ASSERT_TRUE(partition.has_partition_key_end());
        partition_start = ASSERT_RESULT(parse_partition_key(partition.partition_key_start()));
        partition_end = ASSERT_RESULT(parse_partition_key(partition.partition_key_end()));
      }

      // Wait for SST files appear
      for (const auto& t : tablets) {
        ASSERT_OK(WaitForAnySstFiles(cluster_.get(), t.second->tablet_id()));
      }

      // Split middle tablet
      ASSERT_OK(InvokeSplitsAndWaitForDataCompacted(
          table_id, TabletSelector(1, SelectMiddleTabletPolicy())));

      // Prepare expected result.
      const bool is_asc_ordering = ToLowerCase(sort_order) == "asc";
      const auto lower_bound = is_asc_ordering ? partition_start : partition_end;
      const auto upper_bound = is_asc_ordering ? partition_end : partition_start;
      const auto expected_values = PrepareSelectResult(lower_bound, upper_bound);

      // Executing in a loop to check the result after possible cache update.
      for ([[maybe_unused]] auto _ : Range(5)) {
        const auto query = Format(
            "SELECT $0 FROM $1 WHERE $0 > $2 and $0 < $3 ORDER BY $0 $4",
            column, table_name, lower_bound, upper_bound, sort_order);
        LOG(INFO) << "Query: " << query;
        ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>(query)), expected_values);
      }
    }
  }
}


class PgPartitioningTest :
    public PgTabletSplitTest,
    public testing::WithParamInterface<Partitioning> {
};

TEST_P(PgPartitioningTest, PgGatePartitionsListAfterSplit) {
  constexpr auto kNumRows = 2000U;
  constexpr auto kSplitsNumber = 3U;
  const std::string table_name = "test";
  const auto partitioning = GetParam();

  auto conn = ASSERT_RESULT(Connect());

  // Create table and insert data.
  ASSERT_OK(conn.Execute(Format(
      "CREATE TABLE $0(k INT, v INT, PRIMARY KEY (k$1))",
      table_name, partitioning == Partitioning::kHash ? "" : " ASC")));
  ASSERT_OK(conn.Execute(Format(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, 2000) as i", table_name)));

  ASSERT_OK(cluster_->FlushTablets());
  ASSERT_OK(DoLastTabletSplitForTableWithSingleTablet(table_name, kSplitsNumber));

  // We need two read request to updated PG cache. As a result of first request, PG layer will be
  // aware of stale partitions due to new version is returned via response. And the cache update
  // will happen with the second request, before it's been executed.
  auto count = ASSERT_RESULT(FetchTableRowsCount(&conn, table_name));
  ASSERT_EQ(count, kNumRows);

  count = ASSERT_RESULT(FetchTableRowsCount(&conn, table_name));
  ASSERT_EQ(count, kNumRows);

  // Get number of tablets from PG layer.
  PgYbTableProperties props = ASSERT_RESULT(FetchYbTableProperties(&conn, table_name));
  ASSERT_EQ(props.num_tablets, (kSplitsNumber + 1));

  // Unfortunately num_range_key_columns is not set because `yb_table_properties` does not return
  // this value.
  ASSERT_EQ(props.num_hash_key_columns, (partitioning == Partitioning::kHash));
  if (partitioning == Partitioning::kRange) {
    // Additionally we can check split clause for range partitioned table.
    const auto range_clause = ASSERT_RESULT(FetchRangeSplitClause(&conn, table_name));

    // Build expected split clause.
    const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table_name));
    const auto tablets =
        ASSERT_RESULT(ASSERT_RESULT(catalog_manager())->GetTableInfo(table_id)->GetTablets());
    std::stringstream expected_clause;
    expected_clause << "SPLIT AT VALUES (";
    bool need_comma = false;
    for (size_t n = 0; n < tablets.size(); ++n) {
      const auto partition = tablets[n]->LockForRead()->pb.partition();
      if (partition.has_partition_key_start()) {
        if (partition.partition_key_start().empty()) {
          continue;
        }
        if (need_comma) {
          expected_clause << ", ";
        } else {
          need_comma = true;
        }
        expected_clause << "(";
        dockv::SubDocKey partition_key;
        ASSERT_OK(partition_key.FullyDecodeFrom(
            partition.partition_key_start(), dockv::HybridTimeRequired::kFalse));
        const auto& range_keys = partition_key.doc_key().range_group();
        std::for_each(range_keys.begin(), range_keys.end(),
            [&expected_clause, need_comma = false](const auto& key) mutable {
              if (need_comma) {
                expected_clause << ", ";
              } else {
                need_comma = true;
              }
              expected_clause << key.ToString();
        });
        expected_clause << ")";
      }
    }
    expected_clause << ")";
    ASSERT_EQ(range_clause, expected_clause.str());
  }
}

class PgLocksTabletSplitTest : public PgTabletSplitTest {
 protected:
  Result<PGConn> InitConnection(const std::string& table, int num_keys_to_lock) {
    const auto num_rows_str = "10000";
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE TABLE $0(k INT, v INT) SPLIT INTO 1 TABLETS", table));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 SELECT generate_series(1, $1), 0", table, num_rows_str));
    RETURN_NOT_OK(cluster_->FlushTablets());

    RETURN_NOT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    for (auto i = 1 ; i <= num_keys_to_lock ; i++) {
      RETURN_NOT_OK(conn.FetchFormat("SELECT * FROM $0 WHERE k=$1 FOR UPDATE", table, i));
    }
    return conn;
  }

  static constexpr int kMinTxnAgeSeconds = 1;
};

TEST_F(PgLocksTabletSplitTest, TestPgLocks) {
  const auto table = "foo";
  const auto num_keys_to_lock = 1;
  auto conn = ASSERT_RESULT(InitConnection(table, num_keys_to_lock));

  SleepFor(kMinTxnAgeSeconds * 1s * kTimeMultiplier);
  auto locks_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(locks_conn.ExecuteFormat("SET yb_locks_min_txn_age='$0s'", kMinTxnAgeSeconds));
  ASSERT_EQ(ASSERT_RESULT(locks_conn.FetchRow<int64>(
      Format("SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks "
             "WHERE relation = '$0'::regclass", table))), 1);

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table));
  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id));

  SleepFor(FLAGS_cleanup_split_tablets_interval_sec * 2s * kTimeMultiplier);
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return ListTabletIdsForTable(cluster_.get(), table_id).size() == 2;
  }, 5s * kTimeMultiplier, "Wait for clean up of split parent tablet."));

  ASSERT_EQ(ASSERT_RESULT(locks_conn.FetchRow<int64>(
      Format("SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks "
             "WHERE relation = '$0'::regclass", table))), 1);

  const int expected_num_locks_per_key = FLAGS_enable_object_locking_for_table_locks ? 3 : 2;
  ASSERT_EQ(ASSERT_RESULT(locks_conn.FetchRow<int64>(
      Format("SELECT COUNT(*) FROM pg_locks WHERE relation = '$0'::regclass", table))),
      num_keys_to_lock * expected_num_locks_per_key);
}

TEST_F(PgLocksTabletSplitTest, TestPgLocksSplitAfterFetchingParentLocation) {
  const auto table = "foo";
  const auto num_keys_to_lock = 1;
  auto conn = ASSERT_RESULT(InitConnection(table, num_keys_to_lock));

  SleepFor(kMinTxnAgeSeconds * 1s * kTimeMultiplier);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_before_get_locks_status_ms) =
      15 * kTimeMultiplier * 1s / 1ms;
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto locks_conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(locks_conn.ExecuteFormat("SET yb_locks_min_txn_age='$0s'", kMinTxnAgeSeconds));
    auto num_txns = VERIFY_RESULT(locks_conn.FetchRow<int64>(
        Format("SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks "
               "WHERE relation = '$0'::regclass", table)));
    RSTATUS_DCHECK_EQ(num_txns, 1, IllegalState,
        Format("Expected to see $0 (vs $1) transactions in pg_locks "
               "WHERE relation = '$0'::regclass", 1, num_txns, table));
    auto num_locks = VERIFY_RESULT(locks_conn.FetchRow<int64>(
        Format("SELECT COUNT(*) FROM pg_locks WHERE relation = '$0'::regclass", table)));
    const int expected_num_locks_per_key = FLAGS_enable_object_locking_for_table_locks ? 3 : 2;
    RSTATUS_DCHECK_EQ(num_locks, expected_num_locks_per_key * num_keys_to_lock, IllegalState,
                      Format("Expected to see $0 (vs $1) locks",
                          expected_num_locks_per_key * num_keys_to_lock, num_locks));
    return Status::OK();
  });

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table));
  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id));
  ASSERT_OK(status_future.get());
}

class PgPartitioningWaitQueuesOffTest : public PgPartitioningTest {
  void SetUp() override {
    // Disable wait queues to fail faster in case of transactions conflict instead of waiting until
    // request times out.
    EnableFailOnConflict();
    PgPartitioningTest::SetUp();
  }
};

TEST_P(PgPartitioningWaitQueuesOffTest, RowLockWithSplit) {
  constexpr auto* kTableName = "test_table";

  // At least one key should go into second child tablet after split to test the routing behavior.
  constexpr auto kUpdateKeyMin = 1;
  constexpr auto kUpdateKeyMax = 10;
  const auto keys = RangeObject<int>(kUpdateKeyMin, kUpdateKeyMax + 1, /* step = */ 1);

  auto conn = ASSERT_RESULT(Connect());

  const auto* create_table_template = [partitioning = GetParam()] {
    switch (partitioning) {
      case Partitioning::kHash:
        return "CREATE TABLE $0(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS";
      case Partitioning::kRange:
        return "CREATE TABLE $0(k INT, v INT, PRIMARY KEY (k ASC))";
    }
    FATAL_INVALID_ENUM_VALUE(Partitioning, partitioning);
  }();

  ASSERT_OK(conn.ExecuteFormat(create_table_template, kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT generate_series(-100, 100), 0", kTableName));
  ASSERT_OK(cluster_->FlushTablets());

#ifndef NDEBUG
  auto& sync_point = *SyncPoint::GetInstance();
  sync_point.LoadDependency({
      {"TabletServiceImpl::Read::RowMarkExclusive:1", "RowLockWithSplitTest::BeforeSplit"},
      {"RowLockWithSplitTest::AfterSplit", "TabletServiceImpl::Read::RowMarkExclusive:2"},
  });
  sync_point.EnableProcessing();
  auto sync_point_guard = ScopeExit([&sync_point] { sync_point.DisableProcessing(); });
#endif // NDEBUG

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_wait_row_mark_exclusive_count) = keys.size();

  std::vector<PGConn> select_connections;
  select_connections.reserve(keys.size());
  {
    TestThreadHolder select_threads;
    for (const auto& key : keys) {
      select_connections.push_back(ASSERT_RESULT(Connect()));
      select_threads.AddThreadFunctor([&conn = select_connections.back(), kTableName, key] {
        ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
        ASSERT_OK(conn.FetchFormat("SELECT * FROM $0 WHERE k=$1 FOR UPDATE", kTableName, key));
      });
    }

    const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(kTableName));
    TEST_SYNC_POINT("RowLockWithSplitTest::BeforeSplit");
    ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));
    TEST_SYNC_POINT("RowLockWithSplitTest::AfterSplit");
  }

  LOG(INFO) << "Running updates";
  for (const auto& key : keys) {
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    const auto update_status = conn.ExecuteFormat("UPDATE $0 SET v=10 WHERE k=$1", kTableName, key);
    ASSERT_NOK(update_status);
    ASSERT_STR_CONTAINS(
        update_status.ToString(), "could not serialize access due to concurrent update");
    ASSERT_OK(conn.RollbackTransaction());
  }
}

namespace {

template <typename T>
std::string TestParamToString(const testing::TestParamInfo<T>& param_info) {
  return ToString(param_info.param);
}

} // namespace

INSTANTIATE_TEST_CASE_P(
    PgTabletSplitTest,
    PgPartitioningTest,
    ::testing::ValuesIn(test::kPartitioningArray),
    TestParamToString<test::Partitioning>);

INSTANTIATE_TEST_CASE_P(
    PgTabletSplitTest,
    PgPartitioningWaitQueuesOffTest,
    ::testing::ValuesIn(test::kPartitioningArray),
    TestParamToString<test::Partitioning>);

INSTANTIATE_TEST_CASE_P(
    PgTabletSplitTest,
    PgPartitioningVersionTest,
    ::testing::Values(0U, 1U));

class PgDelayedSplitAtFollower : public PgTabletSplitTest {
 protected:
  size_t NumTabletServers() override {
    return 3;
  }
};

// Test scenario:
// 1. 3 tservers: A (leader), B, C
// 2. Transaction inserts a row and flushes all tablets
// 3. Stop C
// 4. Tablet split occurs
// 5. After split completes at A and B, commit the transaction
// 6. Switch leader to C
// 7. Read the row - should return the row
TEST_F(PgDelayedSplitAtFollower, TestDelayedSplitAtFollower) {
  constexpr int kKey = 1000000;
  constexpr int kValue = 100;
  auto conn = ASSERT_RESULT(Connect());

  // Create table with 1 tablet
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  // Insert enough data to create SST files for splitting
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 1000), 0"));

  if (FLAGS_ysql_enable_write_pipelining) {
    // Write pipelining acks the above insert immediately, need to wait for this to be applied
    // before doing the flush + split.
    ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_id));
  }

  // Insert a row in a transaction
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, $1)", kKey, kValue));
  // Make sure every replica has applied all the writes before flushing. Otherwise a lagging
  // follower may flush an empty regular memtable (a no-op) and end up without any level-0 SST file.
  // If such a follower later becomes the leader, GetSplitKey fails with "No SST file at level 0",
  // which is not retried for a manual split, so the split never completes.
  ASSERT_OK(WaitAllReplicasSynchronizedWithLeader(
      cluster_.get(), 30s * kTimeMultiplier, RequireLeaderIsReady::kTrue));
  ASSERT_OK(cluster_->FlushTablets());

  // Stop tserver C (index 2)
  const int target_tserver_idx = 2;
  auto target_tserver = cluster_->mini_tablet_server(target_tserver_idx);
  target_tserver->Shutdown();
  ASSERT_OK(WaitForTableLeaders(cluster_.get(), table_id, 30s, RequireLeaderIsReady::kTrue));

  // Trigger tablet split
  LOG(INFO) << "Triggering tablet split on table_id:" << table_id;
  ASSERT_OK(SplitSingleTablet(table_id));

  // Wait for split to complete on A and B (C is down, so it won't participate)
  // We expect 2 child tablets to be active
  LOG(INFO) << "Waiting for split completion on A and B";
  ASSERT_OK(WaitForSplitCompletion(table_id, 2));

  LOG(INFO) << "Committing transaction";
  ASSERT_OK(conn.CommitTransaction());

  // Wait for a while so that the txn will be applied and then removed from
  // status tablet
  ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_id));

  LOG(INFO) << "Restarting tserver C with TEST_pause_apply_tablet_split=true";
  // Set the flag before restarting - this will affect the tserver when it starts
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_apply_tablet_split) = true;

  // Restart C
  ASSERT_OK(target_tserver->Start());
  ASSERT_OK(target_tserver->WaitStarted());

  // Wait for a while so that the txn and its intents are removed from C. Please note that with mvcc
  // for split op, the txn will not be removed until the split op finishes.
  SleepFor(15s * kTimeMultiplier);
  ASSERT_OK(cluster_->FlushTablets());

  // Reset TEST_pause_apply_tablet_split to false by restart
  LOG(INFO) << "Change TEST_pause_apply_tablet_split to false";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_apply_tablet_split) = false;
  ASSERT_OK(target_tserver->Restart());
  ASSERT_OK(target_tserver->WaitStarted());

  // Check if the row exists on tserver C (index 2) using RowExistsInTablet
  LOG(INFO) << "Checking if row exists on tserver C for all tablets";
  auto tablet_ids = ListActiveTabletIdsForTable(cluster_.get(), table_id);
  ASSERT_GE(tablet_ids.size(), 2) << "Should have at least two child tablet";

  bool found = false;
  for (const auto& tablet_id : tablet_ids) {
    auto exists = RowExistsInTablet(cluster_.get(), client_.get(), table_id, tablet_id, kKey, 2);
    ASSERT_OK(exists);
    if (exists.ok() && *exists) {
      found = true;
      LOG(INFO) << "Found row with key " << kKey << " in tablet " << tablet_id
                << " on tserver " << target_tserver_idx;
      break;
    }
  }

  ASSERT_TRUE(found) << " The row is not found";
}

TEST_F(PgTabletSplitTest, TestWriteId) {
  auto conn = ASSERT_RESULT(Connect());

  // Step 1: Create a table and insert 1000 rows.
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 1000), 0"));
  ASSERT_OK(cluster_->FlushTablets());

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  // Step 2: Start txn1, insert one new row, then flush tablet. The row is flushed to intents sst1
  // file is with WriteId 0.
  auto conn_txn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_txn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_txn1.Execute("INSERT INTO t VALUES (10001, 1)"));
  ASSERT_OK(cluster_->FlushTablets());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  // Step 3: Insert second row in txn1. This row will be flushed to intents sst2 file with WriteId 1
  ASSERT_OK(conn_txn1.Execute("INSERT INTO t VALUES (10003, 2)"));

  // Step 4: Start txn2 and insert one new row. txn2 is never committed, so this ensure intents file
  // sst2 will not be removed after txn1 is committed.
  auto conn_txn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_txn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_txn2.Execute("INSERT INTO t VALUES (10004, 4)"));

  // Step 5: Trigger split and wait for split to complete. After split, intents sst2 file is
  // generated.
  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id, 2));
  LOG(INFO) << "split done";

  // Step 6: Update the row in txn1 and commit txn1. The row has WriteId 2.
  ASSERT_OK(conn_txn1.Execute("UPDATE t SET v = 3 where k = 10003"));
  ASSERT_OK(conn_txn1.CommitTransaction());

  // Wait few seconds to ensure the txn is applied and the intents sst1 is removed. The regular db
  // will be flushed before sst1 was removed.
  SleepFor(15s * kTimeMultiplier);
  LOG(INFO) << "Starting shutdown";

  // Step 7: Restart the tserver with gflags to ensure intents are not flushed during shutdown.
  // During bootstrap, we will replay all entries after split_op, so the write in step 6 will be
  // replayed and inserts to intents db with WriteId 0 (note it is not 2 because the metadata of
  // txn1 was gone after sst1 was removed). Without the fix, it will cause FATAL:
  // "Corruption (yb/docdb/rocksdb_writer.cc:770): Unexpected write id. Expected: 2, found: 0".
  // With the fix, we skip applying txn1 to regular db because it had been applied, it will not
  // trigger the FATAL.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = true;
  auto* tserver = cluster_->mini_tablet_server(0);
  ASSERT_OK(tserver->Restart());
  ASSERT_OK(tserver->WaitStarted());

  // Verify rows exist after restart.
  auto conn_verify = ASSERT_RESULT(Connect());
  for (const auto& [k, expected_v] : std::vector<std::pair<int, int>>{{10001, 1}, {10003, 3}}) {
    auto val = ASSERT_RESULT(conn_verify.FetchRow<int32_t>(
        Format("SELECT v FROM t WHERE k = $0", k)));
    ASSERT_EQ(val, expected_v) << "Mismatch for k=" << k;
  }
}

// Test that reproduces the bug where a transaction's intents are never applied
// when the parent tablet is hidden before the transaction commits.
//
// Scenario:
// 1. A transaction writes intents to the parent tablet (before split).
// 2. The tablet is split and the parent is hidden by the master.
// 3. The transaction commits. The coordinator tries to send UPDATE_TRANSACTION_OP
//    (APPLYING status) to the parent tablet. The master's tablet location lookup
//    returns NotFound because the parent is hidden (catalog_manager.cc), without
//    including the child tablet IDs in the error (unlike the "deleted" case which
//    does include them). The coordinator marks the parent as "applied" without
//    actually sending APPLYING to the child tablets.
// 4. The child tablets never apply the intents. Eventually, Poll detects the
//    transaction as "aborted" (removed from status tablet) and removes the intents.
// 5. The committed data is lost.
TEST_F(PgTabletSplitTest, TestCommitAfterParentHidden) {
  constexpr int kKey = 1000000;
  constexpr int kValue = 42;
  auto conn = ASSERT_RESULT(Connect());

  // Create table with 1 tablet.
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));

  // Insert enough data to create SST files so the tablet can be split.
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 1000), 0"));
  ASSERT_OK(cluster_->FlushTablets());

  // Create a snapshot schedule on the database. This is critical to reproduce the bug:
  // Without a snapshot schedule, after split the parent tablet is DELETED (not hidden),
  // and the master returns NotFound WITH SplitChildTabletIdsData. The coordinator then
  // correctly retries APPLYING with the child tablets.
  // With a snapshot schedule, IsHideOnly() returns true, so the parent is HIDDEN.
  // The master returns NotFound WITHOUT SplitChildTabletIdsData for hidden tablets
  // (catalog_manager.cc:12341), causing the coordinator to incorrectly mark the parent
  // as applied and remove the transaction without ever sending APPLYING to children.
  client::SnapshotTestUtil snapshot_util(*cluster_, client_->proxy_cache());
  ASSERT_RESULT(snapshot_util.CreateSchedule(
      "yugabyte", client::WaitSnapshot::kFalse, 60s, 600s));
  LOG(INFO) << "Created snapshot schedule, waiting for first snapshot";
  SleepFor(5s * kTimeMultiplier);

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  // Get the parent tablet ID before the split so we can verify it's hidden later.
  auto parent_tablet_id = ASSERT_RESULT(GetOnlyTabletId(table_id));
  LOG(INFO) << "Parent tablet ID: " << parent_tablet_id;

  // Start a transaction and write a row. The intents are stored on the parent tablet.
  // Importantly, we do NOT write anything after the split, so the coordinator only
  // knows about the parent tablet in its involved_tablets_ map.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, $1)", kKey, kValue));
  ASSERT_OK(cluster_->FlushTablets());

  // Trigger tablet split.
  LOG(INFO) << "Triggering tablet split on table_id: " << table_id;
  ASSERT_OK(SplitSingleTablet(table_id));

  // Wait for split to complete (2 active child tablets).
  LOG(INFO) << "Waiting for split completion";
  ASSERT_OK(WaitForSplitCompletion(table_id, 2));

  // Explicitly wait for the parent tablet to be HIDDEN in the master's catalog.
  LOG(INFO) << "Waiting for parent tablet to be hidden";
  ASSERT_OK(WaitForTabletHidden(cluster_.get(), parent_tablet_id));

  // Clear MetaCache on all tservers' internal YBClients. This is critical because:
  // The coordinator's tserver may have the parent tablet cached in its MetaCache
  // from before the split.
  LOG(INFO) << "Clearing MetaCache on all tservers";
  ClearAllMetaCachesOnTServers(cluster_.get());

  LOG(INFO) << "Committing transaction";
  ASSERT_OK(conn.CommitTransaction());

  // Wait for the transaction to be fully processed and cleaned up:
  // 1. Coordinator fails to send APPLYING to hidden parent -> marks as applied -> removes txn
  // 2. Child tablets' Poll detects the transaction as "aborted" (unknown at status tablet)
  //    and removes the intents.
  SleepFor(10s * kTimeMultiplier);

  auto read_conn = ASSERT_RESULT(Connect());
  auto val = ASSERT_RESULT(read_conn.FetchRow<int32_t>(
      Format("SELECT v FROM t WHERE k = $0", kKey)));
  ASSERT_EQ(val, kValue);
}

TEST_F(PgTabletSplitTest, AsyncWriteRaceWithSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_write_pipelining) = true;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 1000), 0"));

  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  ASSERT_OK(WaitForIntentsAppliedAndFlush());

  const auto source_tablet_id = ASSERT_RESULT(GetOnlyTabletId(table_id));

  const auto leader_peers =
      ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_EQ(leader_peers.size(), 1);
  const auto leader_peer = leader_peers.front();
  ASSERT_EQ(leader_peer->tablet_id(), source_tablet_id);
  auto source_tablet = ASSERT_RESULT(leader_peer->shared_tablet());
  auto consensus = ASSERT_RESULT(leader_peer->GetRaftConsensus());

  CountDownLatch source_paused(1);
  CountDownLatch resume_latch(1);
  auto& sync_point = *SyncPoint::GetInstance();
  sync_point.SetCallBack(
      "RaftConsensus::UpdateMajorityReplicated::Start",
      [&](void* arg) {
        const auto& tablet_id = *static_cast<const TabletId*>(arg);
        if (tablet_id != source_tablet_id) {
          return;
        }
        source_paused.CountDown();
        resume_latch.Wait();
      });
  sync_point.EnableProcessing();
  auto sync_cleanup = ScopeExit([&]() {
    resume_latch.CountDown();
    sync_point.DisableProcessing();
    sync_point.ClearAllCallBacks();
  });

  ASSERT_OK(SplitTablet(source_tablet_id));

  OpId split_op_id;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        if (source_paused.count() > 0) {
          return false;
        }
        auto result = consensus->TEST_GetLastOpIdWithType(
            consensus::OpIdType::RECEIVED_OPID, consensus::OperationType::SPLIT_OP);
        if (!result.ok() || result->empty()) {
          return false;
        }
        split_op_id = *result;
        return true;
      },
      30s * kTimeMultiplier, "SPLIT_OP appended on leader and update paused"));
  LOG(INFO) << "SPLIT_OP appended at " << split_op_id;

  auto conn_writer = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_writer.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  ASSERT_OK(conn_writer.Execute("SET statement_timeout = 5000"));
  const auto insert_status =
      conn_writer.Execute("INSERT INTO t VALUES (99999, 1)");
  LOG(INFO) << "Racing async INSERT returned: " << insert_status;
  WARN_NOT_OK(conn_writer.RollbackTransaction(), "rollback");

  ASSERT_OK(source_tablet->Flush(
      tablet::FlushMode::kSync, tablet::FlushFlags::kIntents, rocksdb::FlushReason::kTestOnly));

  const auto stored = ASSERT_RESULT(
      source_tablet->GetPersistentState(/* invalid_if_no_new_data = */ false));
  LOG(INFO) << "After race+flush: split_op_id=" << split_op_id
            << " regular_flushed_op_id=" << stored.regular
            << " intents_flushed_op_id=" << stored.intents;

  // If the async-write race fires, the leader wrote an intent at op_id = split_op_id + 1 before
  // the SplitOperation filter rejected it. The flush turns that into an on-disk intents
  // flushed_frontier that's strictly greater than split_op_id - exactly the state that, after
  // split apply, makes the children fail bootstrap with "WAL files missing, or committed op id is
  // incorrect".
  EXPECT_LE(stored.intents.index, split_op_id.index)
      << "Async-write race fired: source intents flushed_frontier (" << stored.intents
      << ") advanced beyond SPLIT_OP (" << split_op_id
      << "). After split apply, this state is propagated into the children via "
         "Tablet::CreateSplitChildTablet's RocksDB checkpoint, and bootstrap of the children on "
         "this replica will fail with TabletBootstrap::PlaySegments's SCHECK.";

  // Make sure split actually completes, and children bootstrap cleanly.
  resume_latch.CountDown();

  ASSERT_OK(WaitForSplitCompletion(table_id, /* expected_active_leaders = */ 2));

  // Force a fresh bootstrap of the children by restarting the only tserver.
  auto* tserver = cluster_->mini_tablet_server(0);
  ASSERT_OK(tserver->Restart());
  ASSERT_OK(tserver->WaitStarted());

  // After restart, both children should come up RUNNING. If the async-write race had
  // leaked an intent past split_op_id, the children's bootstrap would have failed with
  // an IllegalState here.
  ASSERT_OK(
      WaitForTableActiveTabletLeadersPeers(cluster_.get(), table_id, /* num_active_leaders = */ 2));
  ASSERT_OK(WaitAllReplicasReady(cluster_.get(), 20s * kTimeMultiplier));

  auto verify_conn = ASSERT_RESULT(Connect());
  auto count = ASSERT_RESULT(verify_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t"));
  ASSERT_EQ(count, 1000);
}

// Reproduces a data-loss race in SimulateProcessRecentlyAppliedTransactions: during fresh
// bootstrap, if recently_applied={helper} is populated while the loader has not yet reached
// target (whose first_write_ht is lower), SaveToDisk persists min_replay_txn_first_write_ht >
// target.first_write_ht. On the next bootstrap, target is Skip-loaded and target.APPLY fails
// with "Apply of unknown leader_term:-1" and target's row never lands in RegularDB.
TEST_F(PgTabletSplitTest, BootstrapStateLoadRaceFlush) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  // Load the initial rows non-transactionally. A distributed txn here would leave an APPLYING
  // update in the parent's WAL, and TabletBootstrap always replays those (see
  // ShouldReplayOperation) even when already flushed. That replay calls ProcessApply ->
  // loader_.WaitLoaded(id), which deadlocks the children's bootstrap whenever the load txn id
  // sorts after helper_uuid, where the loader is parked by the sync point below.
  ASSERT_OK(conn.Execute("SET yb_disable_transactional_writes = true"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 1000), 0"));
  ASSERT_OK(conn.Execute("RESET yb_disable_transactional_writes"));
  ASSERT_OK(cluster_->FlushTablets());

  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));

  // Open txns with target writing first (so target.first_write_ht < helper.first_write_ht) and
  // helper.UUID < target.UUID (so the loader iterates helper first and the sync point pauses
  // before reaching target). helper writes 100 keys so its metadata lands on every post-split
  // child.
  auto conn_target = ASSERT_RESULT(Connect());
  auto conn_helper = ASSERT_RESULT(Connect());
  Uuid target_uuid;
  Uuid helper_uuid;
  constexpr int kMaxRetries = 100;
  int retries = 0;
  while (retries < kMaxRetries) {
    ASSERT_OK(conn_target.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn_target.Execute("INSERT INTO t VALUES (5001, 5001)"));
    target_uuid = ASSERT_RESULT(conn_target.FetchRow<Uuid>(
        "SELECT yb_get_current_transaction()"));
    ASSERT_OK(conn_helper.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn_helper.Execute(
        "INSERT INTO t SELECT generate_series(6001, 6100), 0"));
    helper_uuid = ASSERT_RESULT(conn_helper.FetchRow<Uuid>(
        "SELECT yb_get_current_transaction()"));
    if (helper_uuid < target_uuid) break;
    ASSERT_OK(conn_target.RollbackTransaction());
    ASSERT_OK(conn_helper.RollbackTransaction());
    ++retries;
  }
  ASSERT_LT(retries, kMaxRetries);

  // Flush intents into SSTs so split children inherit them via hard-link.
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync,
                                   tablet::FlushFlags::kIntents));

  // Set below flags to make the test deterministic
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_intents_flush_max_delay_ms) = 3600000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_delete_intents_sst_files) = false;

  std::atomic<bool> resume_loader{false};
  std::atomic<int> helper_applies_recorded{0};
  SyncPoint::GetInstance()->SetCallBack(
      "TransactionLoader::Executor::LoadedTransaction",
      [&](void* arg) {
        const auto* loaded_id = static_cast<const TransactionId*>(arg);
        if (loaded_id && loaded_id->GetUuid() == helper_uuid) {
          while (!resume_loader.load()) {
            std::this_thread::sleep_for(10ms);
          }
        }
      });
  SyncPoint::GetInstance()->SetCallBack(
      "TransactionParticipant::Impl::AddRecentlyAppliedTransaction",
      [&](void* arg) {
        const auto* id = static_cast<const TransactionId*>(arg);
        if (id && id->GetUuid() == helper_uuid) {
          helper_applies_recorded.fetch_add(1);
        }
      });
  SyncPoint::GetInstance()->EnableProcessing();
  auto sync_point_cleanup = ScopeExit([&] {
    resume_loader.store(true);
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  ASSERT_OK(SplitSingleTablet(table_id));
  ASSERT_OK(WaitForSplitCompletion(table_id, 2));

  // In prod, log segment switch and RBS can trigger FlushBootstrapState. To make the test
  // deterministic, poison each child peer's bootstrap-state file directly by calling
  // FlushBootstrapState in the race state (transactions_loaded_=false, recently_applied={helper},
  // target not yet in transactions_ or recently_applied). DoProcess computes threshold =
  // min(recently_applied) = helper.first_write_ht. Since target writes first,
  // target.first_write_ht < helper.first_write_ht, so the persisted threshold will cause target
  // to be skip-loaded on next bootstrap.
  // ListTableTabletPeers also returns the split-completed parent peer; drop it so counts refer
  // only to the two children that actually run helper.APPLY.
  auto user_peers = ListTableTabletPeers(cluster_.get(), table_id);
  std::erase_if(user_peers, [](const tablet::TabletPeerPtr& peer) {
    return peer->tablet_metadata()->tablet_data_state() !=
           tablet::TabletDataState::TABLET_DATA_READY;
  });
  ASSERT_EQ(user_peers.size(), 2u);

  // helper.APPLY runs against children. The sync point above lets the loader load helper into
  // transactions_, but then blocks it before it can advance to target. ProcessApply(helper)
  // unblocks (last_loaded_ >= helper.id) and moves helper into recently_applied. Wait until
  // that has happened on EVERY child; otherwise a lagging child's flush would see
  // recently_applied={} and compute threshold=kMax (min_running_ht_ stays kInvalid during the
  // race window because TransactionsModifiedUnlocked early-returns when !transactions_loaded_),
  // harmlessly skipping the poison. Note we do NOT commit target yet: with the fix, target.APPLY
  // would block at loader_.WaitLoaded(target) holding the replica-state lock, which would block
  // FlushBootstrapState's TakeSnapshotOfRetryableRequests for the entire pause and prevent the
  // race-window persist.
  ASSERT_OK(conn_helper.CommitTransaction());
  ASSERT_OK(WaitFor(
      [&] { return helper_applies_recorded.load() >= static_cast<int>(user_peers.size()); },
      60s * kTimeMultiplier, "helper added to recently_applied on all children"));

  std::atomic<int> flush_done_count{0};
  TestThreadHolder flush_bootstrap_state_thread;
  for (const auto& peer : user_peers) {
    flush_bootstrap_state_thread.AddThread([&, peer]() {
      WARN_NOT_OK(peer->FlushBootstrapState(), "flush bootstrap state");
      flush_done_count.fetch_add(1);
    });
  }

  // Let the flush-bootstrap-state threads proceed for a brief race window, then release the
  // loader. With the fix (WaitAllLoaded inside SimulateProcess), each flush blocks here until
  // the loader finishes, so we must release the loader before WaitFor(flush_done_count).
  // Without the fix, SimulateProcess returned immediately in the partial-state window; either
  // way, releasing the loader does not change what was persisted.
  resume_loader.store(true);
  ASSERT_OK(WaitFor([&] {
    return flush_done_count.load() == static_cast<int>(user_peers.size());
  }, 60s * kTimeMultiplier, "flush bootstrap state"));

  // Commit target so target.APPLY enters the WAL.
  ASSERT_OK(conn_target.CommitTransaction());

  SyncPoint::GetInstance()->DisableProcessing();
  SyncPoint::GetInstance()->ClearAllCallBacks();

  ASSERT_OK(cluster_->mini_tablet_server(0)->Restart());
  ASSERT_OK(cluster_->mini_tablet_server(0)->WaitStarted());

  // CONSISTENT_PREFIX read served from the tserver's local replica.
  auto tablet_ids = ListActiveTabletIdsForTable(cluster_.get(), table_id);
  ASSERT_EQ(tablet_ids.size(), 2u);

  bool found = false;
  for (const auto& tablet_id : tablet_ids) {
    auto exists = ASSERT_RESULT(RowExistsInTablet(
        cluster_.get(), client_.get(), table_id, tablet_id, 5001, 0));
    if (exists) { found = true; break; }
  }
  LOG(INFO) << "target row k=5001 locally: " << (found ? "YES" : "NO");
  EXPECT_TRUE(found) << "DATA LOSS: target row missing";
}

// The test checks the retried operations (after table lookup failures) use same read time as
// succeeded operations (including case when read time was selected by remote t-server).
TEST_F(PgTabletSplitTest, YB_DEBUG_ONLY_TEST(LookupFailureRetryReadsAtSameTime)) {
  constexpr auto kIterationsLimit = 30;
  constexpr auto kMaxNumUpdateDuringRetry = 10;
  constexpr auto kMinNumUpdateDuringRetry = kMaxNumUpdateDuringRetry / 2;
  static const std::string kTableName = "table_name";

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0(k INT PRIMARY KEY, v INT) SPLIT INTO 3 TABLETS;"
      "INSERT INTO $0 SELECT i, 0 FROM generate_series(1, 1000) i", kTableName));
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName(kTableName));
  const auto namespace_id = ASSERT_RESULT(GetNamespaceIdFromYsqlTableId(table_id));
  std::atomic<size_t> num_updates_total{0};
  const auto& servers = cluster_->mini_tablet_servers();
  ASSERT_EQ(servers.size(), 1);
  TabletLookupFailureEmulator lookup_failure_emulator{
      ASSERT_RESULT(Connect()), Format("UPDATE $0 SET v = v + 1", kTableName), num_updates_total,
      *servers.front()->server()};
  const auto query = Format("SELECT min(v), max(v) FROM $0", kTableName);
  for (const auto level : {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::READ_COMMITTED}) {
    ASSERT_OK(SetDefaultTransactionIsolation(conn, level));
    const auto initial_num_updates = num_updates_total.load(std::memory_order_acquire);
    for (const auto i : std::views::iota(0, kIterationsLimit)) {
      ASSERT_OK(lookup_failure_emulator.RequestFailureOnNextQuery(namespace_id));
      const auto [min_v, max_v] = ASSERT_RESULT((conn.FetchRow<int32_t, int32_t>(query)));
      ASSERT_EQ(min_v, max_v) << "Isolation: " << level << ", iteration: " << i;
      const auto num_updates =
          num_updates_total.load(std::memory_order_acquire) - initial_num_updates;
      if (num_updates >= kMaxNumUpdateDuringRetry) {
        break;
      }
    }
    const auto num_updates =
        num_updates_total.load(std::memory_order_acquire) - initial_num_updates;
    ASSERT_GE(num_updates, kMinNumUpdateDuringRetry) << "Isolation: " << level;
  }

  ASSERT_GT(num_updates_total, 0);
}

// Regression tests for #34580: a hot key with many retained versions is one DocKey too large to
// split. The split must take the boundary after it when that is closer to the target.
class PgTabletSplitHotKeyTest : public PgTabletSplitTest {
 protected:
  // Sizes only need to span several SST data blocks; the ratios between them are what matter.
  static constexpr int kNumColdRows = 2000;   // ~1 KB each => ~2 MB spread over the key space.
  static constexpr int kNumHotUpdates = 300;  // ~8 KB each => ~2.4 MB in a single DocKey.
  static constexpr int kFlushEvery = 60;      // Several SST files, like the original failure.

  struct HotKeySplitResult {
    std::string partition_key;  // Split partition key chosen by GetSplitKeys.
    double heavier_ratio = 0;   // Share of SST data in the larger child after the split.
  };

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_cross_split_key_detection_algorithm) = true;
    // Keep every version of the hot row (also through the post-split compaction).
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 86400;
    PgTabletSplitTest::SetUp();
  }

  // Creates a single-tablet table (k INT, v TEXT) with the given primary key, fills it with ~1 KB
  // cold rows k = 1..kNumColdRows (except hot_k) and one hot row k = hot_k that is updated
  // kNumHotUpdates times with ~8 KB values. Then checks the 2-way split key and performs the split.
  Result<HotKeySplitResult> SplitTableWithLargeHotKey(
      const std::string& table, const std::string& primary_key, const std::string& split_clause,
      int32_t hot_k) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0(k INT, v TEXT, PRIMARY KEY ($1)) $2", table, primary_key, split_clause));
    const auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));

    // Referencing i re-evaluates the subquery per row; referencing g keeps string_agg in the
    // subquery rather than the outer query.
    RETURN_NOT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 SELECT i, "
        "(SELECT string_agg(md5(random()::text || i::text || g::text), '') "
        "FROM generate_series(1, 32) g) "
        "FROM generate_series(1, $1) i WHERE i <> $2", table, kNumColdRows, hot_k));
    RETURN_NOT_OK(cluster_->FlushTablets());

    // Hot row: one key, many 8 KB versions.
    RETURN_NOT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, 'init')", table, hot_k));
    for (int i = 1; i <= kNumHotUpdates; ++i) {
      RETURN_NOT_OK(conn.ExecuteFormat(
          "UPDATE $0 SET v = "
          "(SELECT string_agg(md5(random()::text), '') FROM generate_series(1, 256)) "
          "WHERE k = $1", table, hot_k));
      if (i % kFlushEvery == 0) {
        RETURN_NOT_OK(cluster_->FlushTablets());
      }
    }
    RETURN_NOT_OK(cluster_->FlushTablets());

    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(peers.size(), 1, IllegalState, "Expected a single tablet");
    const auto parent_id = peers.front()->tablet_id();
    RETURN_NOT_OK(WaitForAnySstFiles(cluster_.get(), parent_id));
    auto parent = VERIFY_RESULT(peers.front()->shared_tablet());
    LOG(INFO) << "Parent SST size: " << parent->GetCurrentVersionSstFilesSize();

    // Direct check of the chosen split key.
    const auto split_keys = VERIFY_RESULT(parent->GetSplitKeys(kDefaultNumSplitParts));
    SCHECK_EQ(split_keys.partition_keys.size(), 1, IllegalState, "Expected one split key");
    HotKeySplitResult result{.partition_key = split_keys.partition_keys[0]};
    LOG(INFO) << "Split partition key: " << Slice(result.partition_key).ToDebugHexString();

    // Actually split and measure the children after post-split compaction.
    RETURN_NOT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), parent_id));
    peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(peers.size(), 2, IllegalState, "Expected two child tablets");
    uint64_t total = 0, heavier = 0;
    for (const auto& peer : peers) {
      auto child = VERIFY_RESULT(peer->shared_tablet());
      const auto size = child->GetCurrentVersionSstFilesSize();
      const auto partition = child->metadata()->partition();
      LOG(INFO) << "Child " << peer->tablet_id()
                << " [" << Slice(partition->partition_key_start()).ToDebugHexString() << ", "
                << Slice(partition->partition_key_end()).ToDebugHexString() << ")"
                << " SST size: " << size;
      total += size;
      heavier = std::max(heavier, size);
    }
    result.heavier_ratio = static_cast<double>(heavier) / total;
    LOG(INFO) << "Heavier child share: " << result.heavier_ratio;
    return result;
  }
};

// Hash partitioning: the split after the hot key is hash + 1.
TEST_F(PgTabletSplitHotKeyTest, YB_DISABLE_TEST_IN_SANITIZERS(HashPartitioned)) {
  // A hash ~10% into the hash space gives [cold ~0.2MB][hot ~2.4MB][cold ~1.8MB]: the midpoint
  // is inside the hot key and the split after it (~2.6MB) is closer than the split before it
  // (~0.2MB).
  int32_t hot_k = kNumColdRows + 1;
  uint16_t hot_hash = 0;
  for (;; ++hot_k) {
    std::string tmp;
    QLValuePB value;
    value.set_int32_value(hot_k);
    AppendToKey(value, &tmp);
    hot_hash = YBPartition::HashColumnCompoundValue(tmp);
    if (hot_hash >= 0x1800 && hot_hash < 0x1A00) {
      break;
    }
  }
  LOG(INFO) << "Hot key k=" << hot_k << " hash=0x" << std::hex << hot_hash << std::dec;

  const auto result = ASSERT_RESULT(SplitTableWithLargeHotKey(
      "hot_key_hash", "k HASH", "SPLIT INTO 1 TABLETS", hot_k));
  const auto split_hash = dockv::PartitionSchema::DecodeMultiColumnHashValue(result.partition_key);

  // The hot key itself can't be split: splitting before it puts ~95% in one child, splitting
  // after it (hash + 1) gives ~60%. The closer legal split must win.
  EXPECT_EQ(split_hash, hot_hash + 1) << "Split was not placed after the hot key";
  EXPECT_LT(result.heavier_ratio, 0.7) << "Split is lopsided";
}

// Range partitioning: the split after the hot key is the next existing DocKey, which
// NextSplitBoundary finds by seeking past every record of the hot DocKey.
TEST_F(PgTabletSplitHotKeyTest, YB_DISABLE_TEST_IN_SANITIZERS(RangePartitioned)) {
  // Keys are ordered by value, so a hot key 10% of the way through the cold keys gives the same
  // layout as the hash test: [cold ~0.2MB][hot ~2.4MB][cold ~1.8MB].
  constexpr int32_t kHotK = kNumColdRows / 10;
  LOG(INFO) << "Hot key k=" << kHotK;

  // For range partitioning the partition key is the encoded DocKey.
  const auto doc_key = [](int32_t k) {
    return dockv::DocKey(dockv::KeyEntryValues{dockv::KeyEntryValue::Int32(k)})
        .Encode().ToStringBuffer();
  };
  const auto result = ASSERT_RESULT(SplitTableWithLargeHotKey(
      "hot_key_range", "k ASC", /* split_clause = */ "", kHotK));

  // The DocKey right after the hot key is k = kHotK + 1.
  EXPECT_EQ(Slice(result.partition_key).ToDebugHexString(),
            Slice(doc_key(kHotK + 1)).ToDebugHexString())
      << "Split was not placed after the hot key";
  EXPECT_LT(result.heavier_ratio, 0.7) << "Split is lopsided";
}

} // namespace yb::pgwrapper
