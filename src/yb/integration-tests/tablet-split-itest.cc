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
#include <chrono>
#include <limits>
#include <unordered_map>
#include <thread>

#include <gtest/gtest.h>

#include "yb/client/meta_cache.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table.h"
#include "yb/client/table_alterer.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/entity_ids_types.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_util.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log.messages.h"
#include "yb/consensus/log_reader.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/dockv/doc_key.h"
#include "yb/docdb/docdb_test_util.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/dynamic_annotations.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/strings/util.h"

#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/create-table-itest-base.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/redis_table_test_base.h"
#include "yb/integration-tests/tablet-split-itest-base.h"
#include "yb/integration-tests/test_workload.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_admin.pb.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_cluster_client.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_error.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/tablet_split_manager.h"
#include "yb/master/ts_descriptor.h"

#include "yb/qlexpr/ql_expr.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/listener.h"
#include "yb/rocksdb/metadata.h"
#include "yb/rocksdb/table/block_based_table_reader.h"
#include "yb/rocksdb/table/index_reader.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tools/yb-admin_client.h"

#include "yb/tserver/full_compaction_manager.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_admin.pb.h"
#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/async_util.h"
#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/format.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/protobuf_util.h"
#include "yb/util/random_util.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status.h"
#include "yb/util/status_callback.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

using std::string;
using std::vector;

using yb::test::Partitioning;
using yb::test::kPartitioningArray;

using namespace std::literals;  // NOLINT
using namespace yb::client::kv_table_test; // NOLINT

DECLARE_int64(db_block_size_bytes);
DECLARE_int64(db_min_keys_per_index_block);
DECLARE_int64(db_write_buffer_size);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_maintenance_manager);
DECLARE_int32(load_balancer_max_concurrent_adds);
DECLARE_int32(load_balancer_max_concurrent_removals);
DECLARE_int32(load_balancer_max_concurrent_moves);
DECLARE_int32(maintenance_manager_polling_interval_ms);
DECLARE_int64(rocksdb_compact_flush_rate_limit_bytes_per_sec);
DECLARE_int64(TEST_rocksdb_compact_rate_limit_bytes_per_sec);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(TEST_do_not_start_election_test_only);
DECLARE_int32(TEST_apply_tablet_split_inject_delay_ms);
DECLARE_int32(heartbeat_interval_ms);
DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(raft_heartbeat_interval_ms);
DECLARE_double(leader_failure_max_missed_heartbeat_periods);
DECLARE_bool(TEST_skip_deleting_split_tablets);
DECLARE_uint64(tablet_split_limit_per_table);
DECLARE_bool(TEST_pause_before_full_compaction);
DECLARE_bool(TEST_pause_apply_tablet_split);
DECLARE_int32(TEST_slowdown_backfill_alter_table_rpcs_ms);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_int32(rocksdb_base_background_compactions);
DECLARE_int32(rocksdb_max_background_compactions);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(TEST_simulate_long_remote_bootstrap_sec);
DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(TEST_pause_rbs_before_download_wal);
DECLARE_int64(tablet_split_low_phase_shard_count_per_node);
DECLARE_int64(tablet_split_high_phase_shard_count_per_node);
DECLARE_int64(tablet_split_low_phase_size_threshold_bytes);
DECLARE_int64(tablet_split_high_phase_size_threshold_bytes);
DECLARE_int64(tablet_force_split_threshold_bytes);
DECLARE_int32(tserver_heartbeat_metrics_interval_ms);
DECLARE_bool(TEST_validate_all_tablet_candidates);
DECLARE_uint64(outstanding_tablet_split_limit);
DECLARE_int64(outstanding_tablet_split_limit_per_tserver);
DECLARE_uint64(tablet_split_rejected_candidates_log_interval_secs);
DECLARE_int32(process_split_tablet_candidates_interval_msec);
DECLARE_double(TEST_fail_tablet_split_probability);
DECLARE_bool(TEST_skip_post_split_compaction);
DECLARE_int32(TEST_nodes_per_cloud);
DECLARE_int32(replication_factor);
DECLARE_int32(txn_max_apply_batch_records);
DECLARE_int32(TEST_pause_and_skip_apply_intents_task_loop_ms);
DECLARE_bool(TEST_pause_rbs_before_download_wal);
DECLARE_bool(TEST_pause_tserver_get_split_key);
DECLARE_bool(TEST_reject_delete_not_serving_tablet_rpc);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int64(db_block_cache_size_bytes);
DECLARE_uint64(rocksdb_max_file_size_for_compaction);
DECLARE_uint64(prevent_split_for_ttl_tables_for_seconds);
DECLARE_bool(sort_automatic_tablet_splitting_candidates);
DECLARE_int32(intents_flush_max_delay_ms);
DECLARE_int32(index_block_restart_interval);
DECLARE_bool(TEST_error_after_registering_split_tablets);
DECLARE_bool(TEST_pause_before_send_hinted_election);
DECLARE_bool(TEST_skip_election_when_fail_detected);
DECLARE_int32(scheduled_full_compaction_frequency_hours);
DECLARE_int32(scheduled_full_compaction_jitter_factor_percentage);
DECLARE_bool(TEST_asyncrpc_finished_set_timedout);
DECLARE_bool(enable_copy_retryable_requests_from_parent);
DECLARE_bool(enable_flush_retryable_requests);
DECLARE_int32(max_create_tablets_per_ts);
DECLARE_bool(tablet_split_use_middle_user_key);
DECLARE_double(tablet_split_min_size_ratio);
DECLARE_int32(num_tablets_to_open_simultaneously);
DECLARE_bool(TEST_wait_for_split_parent_running_on_open);
DECLARE_int32(unresponsive_ts_rpc_retry_limit);

METRIC_DECLARE_gauge_uint64(tablet_split_candidates);
METRIC_DECLARE_gauge_uint64(outstanding_tablet_splits);

namespace yb {

class TabletSplitITestWithIsolationLevel
    : public TabletSplitITest,
      public testing::WithParamInterface<IsolationLevel> {
 public:
  void SetUp() override {
    SetIsolationLevel(GetParam());
    TabletSplitITest::SetUp();
  }
};

// Tests splitting of the single tablet in following steps:
// - Create single-tablet table and populates it with specified number of rows.
// - Do full scan using `select count(*)`.
// - Send SplitTablet RPC to the tablet leader.
// - After tablet split is completed - check that new tablets have exactly the same rows.
// - Check that source tablet is rejecting reads and writes.
// - Do full scan using `select count(*)`.
// - Restart cluster.
// - ClusterVerifier will check cluster integrity at the end of the test.

TEST_P(TabletSplitITestWithIsolationLevel, SplitSingleTablet) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  // TODO(tsplit): add delay of applying part of intents after tablet is split.
  // TODO(tsplit): test split during long-running transactions.

  constexpr auto kNumRows = kDefaultNumRows;

  bool wait_for_intents = GetParam() != NON_TRANSACTIONAL;
  const auto source_tablet_id =
      ASSERT_RESULT(CreateSingleTabletAndSplit(kNumRows, wait_for_intents));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;

  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets =*/ 2));

  ASSERT_OK(CheckRowsCount(kNumRows));

  ASSERT_OK(WriteRows(kNumRows, kNumRows + 1));

  ASSERT_OK(cluster_->RestartSync());

  // Wait previous writes to be replicated and LB to stabilize as we are going to check all peers.
  ASSERT_OK(cluster_->WaitForLoadBalancerToStabilize(
      RegularBuildVsDebugVsSanitizers(10s, 20s, 30s)));
  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows * 2));
}

TEST_F(TabletSplitITest, SplitHashTabletNWays) {
  // TODO(nway-tsplit): Parameterize test to multi-way splits.
  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();

  // Write rows and compute N - 1 split points.
  auto hash_interval = ASSERT_RESULT(WriteRowsAndFlush(kNumRows));
  const auto interval_size = hash_interval.second - hash_interval.first + 1;
  const auto split_factor = cluster_->GetSplitFactor();
  ASSERT_GE(interval_size, split_factor);
  const auto step_size = interval_size / split_factor;
  std::vector<docdb::DocKeyHash> split_hash_codes;
  for (auto i = 1; i < split_factor; ++i) {
    auto split_hash = hash_interval.first + i * step_size;
    ASSERT_LT(split_hash, hash_interval.second);
    split_hash_codes.push_back(split_hash);
  }

  ASSERT_EQ(split_factor - 1, split_hash_codes.size());
  ASSERT_OK(SplitTabletAndValidate(split_hash_codes, kNumRows));
}

TEST_F(TabletSplitITest, SplitTabletIsAsync) {
  constexpr auto kNumRows = kDefaultNumRows;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;

  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));

  for (auto peer : ASSERT_RESULT(ListTestTableActiveTabletPeers())) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    EXPECT_FALSE(tablet->metadata()->rocksdb_parent_data_compacted());
  }
  std::this_thread::sleep_for(1s * kTimeMultiplier);
  for (auto peer : ASSERT_RESULT(ListTestTableActiveTabletPeers())) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    EXPECT_FALSE(tablet->metadata()->rocksdb_parent_data_compacted());
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));
}

TEST_F(TabletSplitITest, ParentTabletCleanup) {
  constexpr auto kNumRows = kDefaultNumRows;

  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));

  // This will make client first try to access deleted tablet and that should be handled correctly.
  ASSERT_OK(CheckRowsCount(kNumRows));
}

// Checks that applying a tablet split leaves the split parent's consensus metadata file alone.
TEST_F(TabletSplitITest, ParentConsensusMetadataPreservedAcrossSplit) {
  google::FlagSaver flag_saver;
  // Keep the parent around so its cmeta file is not deleted before we can re-read it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kDefaultNumRows));

  const auto parent_tablet_id =
      ASSERT_RESULT(GetSingleTestTabletInfo(ASSERT_RESULT(catalog_manager())))->id();

  struct MetaSnapshot {
    int64_t current_term;
    bool has_voted_for;
    std::string voted_for;

    bool operator <=(const MetaSnapshot& other) const {
      if (current_term != other.current_term) {
        return current_term < other.current_term;
      }
      return !has_voted_for || (other.has_voted_for && voted_for == other.voted_for);
    }

    std::string ToString() const {
      return Format("{ term: $0, voted_for: $1 }", current_term,
                    has_voted_for ? voted_for : "<none>");
    }
  };

  // Keyed by tserver uuid.
  using MetaSnapshots = std::unordered_map<std::string, MetaSnapshot>;

  // Reads the parent cmeta straight off disk on every tserver that has one. ConsensusMetadata is
  // written via a temp file plus atomic rename, so this is safe to do while the peer is running.
  auto read_parent_cmeta = [this, &parent_tablet_id]() -> Result<MetaSnapshots> {
    MetaSnapshots result;
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      auto& fs_manager = cluster_->mini_tablet_server(i)->fs_manager();
      std::unique_ptr<consensus::ConsensusMetadata> cmeta;
      auto status = consensus::ConsensusMetadata::Load(
          &fs_manager, parent_tablet_id, fs_manager.uuid(), &cmeta);
      if (status.IsNotFound()) {
        // This tserver does not host a replica of the parent tablet.
        continue;
      }
      RETURN_NOT_OK(status);
      result.emplace(
          fs_manager.uuid(),
          MetaSnapshot{
              .current_term = cmeta->current_term(),
              .has_voted_for = cmeta->has_voted_for(),
              .voted_for = cmeta->has_voted_for() ? cmeta->voted_for() : std::string(),
          });
    }
    return result;
  };

  const auto before = ASSERT_RESULT(read_parent_cmeta());
  ASSERT_FALSE(before.empty()) << "No parent cmeta found on disk on any tserver";

  // At least one replica must have a recorded vote.
  ASSERT_TRUE(std::any_of(before.begin(), before.end(), [](const auto& entry) {
    return entry.second.has_voted_for;
  })) << "No replica had voted_for set before the split; test would not be meaningful";

  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets = */ 2, /* expected_split_tablets = */ 1));

  const auto after = ASSERT_RESULT(read_parent_cmeta());

  // Check that no tserver's parent cmeta lost its term or vote.
  for (const auto& [ts_uuid, before_snapshot] : before) {
    auto it = after.find(ts_uuid);
    ASSERT_NE(it, after.end()) << "Parent cmeta disappeared on TS " << ts_uuid;
    const auto& after_snapshot = it->second;

    ASSERT_TRUE(before_snapshot <= after_snapshot)
        << "cmeta unexpected: parent " << parent_tablet_id << " TS: " << ts_uuid
        << " before: " << before_snapshot.ToString() << " after: " << after_snapshot.ToString();
  }
}

namespace {

// Waits until the tablet is gone from both its table's tablets_ and the catalog manager's
// tablet_map_, and returns the split children a lookup for it now reports.
constexpr auto kTabletRemovedTimeout = 30s * kTimeMultiplier;

Result<std::vector<TabletId>> WaitForTabletRemoved(
    master::CatalogManagerIf& catalog_mgr, const master::TableInfo& table_info,
    const TabletId& tablet_id, MonoDelta timeout = kTabletRemovedTimeout) {
  std::vector<TabletId> split_child_ids;
  RETURN_NOT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto tablet = catalog_mgr.GetTabletInfo(tablet_id);
        if (tablet.ok()) {
          return false;
        }
        if (!tablet.status().IsDeleted()) {
          return tablet.status();
        }
        const auto tablets = VERIFY_RESULT(table_info.GetTabletsIncludeInactive());
        SCHECK(
            std::ranges::find_if(tablets, [&tablet_id](const auto& t) {
              return t->tablet_id() == tablet_id;
            }) == tablets.end(),
            IllegalState, "Tablet erased from tablet_map_ but still in tablets_");
        split_child_ids = SplitChildTabletIdsData(tablet.status()).value();
        return true;
      },
      timeout, Format("Wait for tablet $0 to be removed", tablet_id)));
  return split_child_ids;
}

} // namespace

// Test for #15043
TEST_F(TabletSplitITest, DeletedParentTabletRemovedFromTableMaps) {
  const auto parent_tablet_id = ASSERT_RESULT(CreateSingleTabletAndSplit(kDefaultNumRows));

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto table_id = ASSERT_RESULT(GetTestTableId());
  const auto table_info = ASSERT_NOTNULL(catalog_mgr->GetTableInfo(table_id));
  std::vector<TabletId> child_ids;
  for (const auto& tablet : ASSERT_RESULT(table_info->GetTablets())) {
    child_ids.push_back(tablet->tablet_id());
  }
  ASSERT_EQ(child_ids.size(), 2);

  // Nothing here retains the parent, so it is deleted and removed. A lookup for it must still name
  // its children: that is how a client holding a stale parent location finds them.
  auto split_child_ids =
      ASSERT_RESULT(WaitForTabletRemoved(*catalog_mgr, *table_info, parent_tablet_id));
  std::ranges::sort(child_ids);
  std::ranges::sort(split_child_ids);
  ASSERT_EQ(split_child_ids, child_ids);
}

// A deleted split parent must stay out of the maps after a master restart, whether the loader
// skips it or the cleanup removes it again.
TEST_F(TabletSplitITest, DeletedParentTabletRemovedAfterRestart) {
  const auto parent_tablet_id = ASSERT_RESULT(CreateSingleTabletAndSplit(kDefaultNumRows));
  ASSERT_OK(cluster_->RestartSync());

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto table_id = ASSERT_RESULT(GetTestTableId());
  const auto table_info = ASSERT_NOTNULL(catalog_mgr->GetTableInfo(table_id));
  ASSERT_RESULT(WaitForTabletRemoved(*catalog_mgr, *table_info, parent_tablet_id));
}

// Under a snapshot schedule a split parent is hidden, not deleted. It must stay in
// TableInfo::tablets_ while retained so PITR can restore to before the split, and be removed once
// it ages out of the retention window and is deleted.
TEST_F(TabletSplitITest, HiddenParentTabletRemovedFromTableMapsAfterRetention) {
  constexpr auto kNumRows = kDefaultNumRows;
  constexpr auto kInterval = 1s;
  constexpr auto kRetention = 5s * kTimeMultiplier;

  CreateSingleTablet();

  auto snapshot_util = std::make_unique<client::SnapshotTestUtil>();
  snapshot_util->SetProxy(&client_->proxy_cache());
  snapshot_util->SetCluster(cluster_.get());
  ASSERT_RESULT(snapshot_util->CreateSchedule(
      table_, client::kTableName.namespace_type(), client::kTableName.namespace_name(),
      client::WaitSnapshot::kTrue, kInterval, kRetention));

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  const auto parent_tablet_id = ASSERT_RESULT(SplitTabletAndValidate(
      split_hash_code, kNumRows, /* parent_tablet_protected_from_deletion = */ true));

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto table_id = ASSERT_RESULT(GetTestTableId());
  const auto table_info = ASSERT_NOTNULL(catalog_mgr->GetTableInfo(table_id));
  auto parent_in_tablets = [&]() -> Result<bool> {
    const auto tablets = VERIFY_RESULT(table_info->GetTabletsIncludeInactive());
    return std::ranges::find_if(tablets, [&parent_tablet_id](const auto& tablet) {
             return tablet->tablet_id() == parent_tablet_id;
           }) != tablets.end();
  };

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        // Read tablets_ before the tablet's state: only a DELETED tablet is removed, so if the
        // parent is still not deleted afterwards it must have been listed.
        const auto listed = VERIFY_RESULT(parent_in_tablets());
        auto parent = VERIFY_RESULT(catalog_mgr->GetTabletInfo(parent_tablet_id));
        auto parent_lock = parent->LockForRead();
        SCHECK(
            !parent_lock->is_deleted(), IllegalState, "Split parent deleted before it was hidden");
        if (!parent_lock->is_hidden()) {
          return false;
        }
        SCHECK(listed, IllegalState, "Retained hidden parent was removed from tablets_");
        return true;
      },
      30s * kTimeMultiplier, "Wait for split parent to become hidden"));

  ASSERT_RESULT(
      WaitForTabletRemoved(*catalog_mgr, *table_info, parent_tablet_id, 120s * kTimeMultiplier));
}

// Test for #31936, ensure that marking all_tablets as stale forces a full tablet lookup, even if
// each tablet in all_tablets is individually looked up and un-staled.
TEST_F(TabletSplitITest, LookupAllTabletsRefreshesAfterSplit) {
  // Keep parent around so a by-id lookup against it returns a location instead of "Tablet hidden".
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kDefaultNumRows));

  const client::YBTableName table_name = table_->name();
  auto table_ptr = ASSERT_RESULT(client_->OpenTable(table_name));

  // Populate all_tablets, it should just contain the parent tablet now.
  auto initial_tablets =
      ASSERT_RESULT(client_->LookupAllTabletsFuture(table_ptr, CoarseMonoClock::now() + 30s).get());
  ASSERT_EQ(initial_tablets.size(), 1);
  const TabletId parent_id = initial_tablets[0]->tablet_id();
  ASSERT_FALSE(initial_tablets[0]->stale());

  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /*expected_non_split_tablets=*/2, /*expected_split_tablets=*/1));

  // Trigger cache invalidation: mark partitions stale, then issue a lookup that refreshes them.
  table_ptr->MarkPartitionsAsStale();

  Synchronizer refresh_sync;
  client_->LookupTabletByKey(
      table_ptr, /*partition_key=*/std::string(), CoarseMonoClock::now() + 30s,
      [&refresh_sync](const Result<client::internal::RemoteTabletPtr>& r) {
        refresh_sync.StatusCB(r.ok() ? Status::OK() : r.status());
      });
  ASSERT_OK(refresh_sync.Wait());

  // A by-id lookup on the parent refreshes its shared RemoteTablet (no longer marked stale now).
  Synchronizer lookup_sync;
  client_->LookupTabletById(
      parent_id, table_ptr, master::IncludeHidden::kTrue, master::IncludeDeleted::kFalse,
      CoarseMonoClock::now() + 30s,
      [&lookup_sync](const Result<client::internal::RemoteTabletPtr>& r) {
        lookup_sync.StatusCB(r.ok() ? Status::OK() : r.status());
      },
      client::UseCache::kFalse);
  ASSERT_OK(lookup_sync.Wait());

  // Now call LookupAllTablets and ensure it does the lookup (i.e., returns the children tablets).
  auto post_split_tablets =
      ASSERT_RESULT(client_->LookupAllTabletsFuture(table_ptr, CoarseMonoClock::now() + 30s).get());

  EXPECT_EQ(post_split_tablets.size(), 2u)
      << "LookupAllTabletsFuture should return both children after a split, "
         "not the cached pre-split parent.";
  for (const auto& tablet : post_split_tablets) {
    EXPECT_NE(tablet->tablet_id(), parent_id) << "parent leaked back into all_tablets";
  }
}

// GH#34286: LookupAllTablets with a table opened after a split must not return the tablets cached
// before the split.
TEST_F(TabletSplitITest, LookupAllTabletsWithTableOpenedAfterSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kDefaultNumRows));

  const client::YBTableName table_name = table_->name();
  auto pre_split_table = ASSERT_RESULT(client_->OpenTable(table_name));
  auto initial_tablets = ASSERT_RESULT(
      client_->LookupAllTabletsFuture(pre_split_table, CoarseMonoClock::now() + 30s).get());
  ASSERT_EQ(initial_tablets.size(), 1);
  const TabletId parent_id = initial_tablets[0]->tablet_id();

  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /*expected_non_split_tablets=*/2, /*expected_split_tablets=*/1));

  auto post_split_table = ASSERT_RESULT(client_->OpenTable(table_name));
  ASSERT_GT(
      post_split_table->GetPartitionListVersion(), pre_split_table->GetPartitionListVersion());
  auto post_split_tablets = ASSERT_RESULT(
      client_->LookupAllTabletsFuture(post_split_table, CoarseMonoClock::now() + 30s).get());
  ASSERT_EQ(post_split_tablets.size(), 2);
  for (const auto& tablet : post_split_tablets) {
    ASSERT_NE(tablet->tablet_id(), parent_id);
  }
}

TEST_F(TabletSplitITest, BootstrapStateCopiedToChildren) {
  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(
      kDefaultNumRows, /*wait_for_intents=*/true));

  for (auto& tablet_peer : ASSERT_RESULT(ListTestTableActiveTabletPeers())) {
    // A follower may not have applied the write op yet, in which case its retryable requests are
    // empty and FlushBootstrapState finds nothing to save (no file on disk). Retry the flush until
    // the state is actually persisted so the subsequent split copies it to every child replica.
    ASSERT_OK(WaitFor([&tablet_peer]() -> bool {
      WARN_NOT_OK(tablet_peer->FlushBootstrapState(), "Failed to flush bootstrap state");
      return tablet_peer->TEST_HasBootstrapStateOnDisk();
    }, 30s, "Parent bootstrap state flushed to disk on all replicas"));
  }
  StringWaiterLogSink yes_sink{": Initialized TabletBootstrapStateManager, found a file ? yes"};
  StringWaiterLogSink no_sink{": Initialized TabletBootstrapStateManager, found a file ? no"};
  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(30s));
  // 2 children * 3 replicas. A lagging replica may receive its children via remote bootstrap, which
  // initializes the bootstrap state manager later than the post-split compaction wait completes, so
  // wait for all 6 replicas to report the copied file instead of checking the count immediately.
  ASSERT_OK(WaitFor([&yes_sink]() -> bool {
    return yes_sink.GetEventCount() >= 6;
  }, 30s, "All 6 child replicas initialized bootstrap state from copied file"));
  ASSERT_EQ(yes_sink.GetEventCount(), 6);
  ASSERT_EQ(no_sink.GetEventCount(), 0);
}

class TabletSplitNoBlockCacheITest : public TabletSplitITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_cache_size_bytes) = -2;
    TabletSplitITest::SetUp();
  }
};

TEST_F_EX(TabletSplitITest, TestInitiatesCompactionAfterSplit, TabletSplitNoBlockCacheITest) {
  // This test is very tight to SST file byte size, so disable packed row to keep current checks.
  docdb::DisableYcqlPackedRow();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 5;
  constexpr auto kNumRows = kDefaultNumRows;
  constexpr auto kNumPostSplitTablets = 2;

  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));

  ASSERT_OK(SplitTabletAndValidate(split_hash_code, kNumRows));
  ASSERT_OK(LoggedWaitFor(
      [this]() -> Result<bool> {
        const auto count = VERIFY_RESULT(NumTestTableTabletPeersPostSplitCompacted());
        return count >= kNumPostSplitTablets * ANNOTATE_UNPROTECTED_READ(FLAGS_replication_factor);
      },
      15s * kTimeMultiplier, "Waiting for post-split tablets to be post split compacted..."));

  // Get the sum of compaction bytes read by each child tablet replica grouped by peer uuid
  auto replicas = ListTableActiveTabletPeers(cluster_.get(), ASSERT_RESULT(GetTestTableId()));
  ASSERT_EQ(replicas.size(),
            kNumPostSplitTablets * ANNOTATE_UNPROTECTED_READ(FLAGS_replication_factor));
  std::unordered_map<std::string, uint64_t> child_replicas_bytes_read;
  for (const auto& replica : replicas) {
    auto tablet = ASSERT_RESULT(replica->shared_tablet());
    auto replica_bytes =
        tablet->regulardb_statistics()->getTickerCount(rocksdb::Tickers::COMPACT_READ_BYTES);
    ASSERT_GT(replica_bytes, 0) << "Expected replica's read bytes to be greater than zero.";
    child_replicas_bytes_read[replica->permanent_uuid()] += replica_bytes;
  }

  // Get parent tablet's bytes written and also check value is the same for all replicas
  replicas = ASSERT_RESULT(ListSplitCompleteTabletPeers());
  ASSERT_EQ(replicas.size(), ANNOTATE_UNPROTECTED_READ(FLAGS_replication_factor));
  uint64_t pre_split_sst_files_size = 0;
  for (const auto& replica : replicas) {
    auto tablet = ASSERT_RESULT(replica->shared_tablet());
    auto replica_bytes = tablet->GetCurrentVersionSstFilesSize();
    ASSERT_GT(replica_bytes, 0) << "Expected replica's SST file size to be greater than zero.";
    if (pre_split_sst_files_size == 0) {
      pre_split_sst_files_size = replica_bytes;
    } else {
      ASSERT_EQ(replica_bytes, pre_split_sst_files_size)
          << "Expected the number of SST files size at each replica to be the same.";
    }
  }

  // Make sure that during child tablets compaction we don't read the same row twice, in other words
  // we don't process parent tablet rows that are not served by child tablet. A specific scaling
  // factor is used to measure relation between child replicas bytes read and parent SST files
  // due to unpredictable space overhead for reading files and SST files sturcture after the split.
  constexpr double kScalingFactor = 1.05;
  const double child_replicas_bytes_read_upper_bound = pre_split_sst_files_size * kScalingFactor;
  uint64_t post_split_bytes_read = 0;
  for (const auto& replica_stat : child_replicas_bytes_read) {
    if (post_split_bytes_read == 0) {
      post_split_bytes_read = replica_stat.second;
    } else {
      ASSERT_EQ(replica_stat.second, post_split_bytes_read);
    }
    // There are two ways to resolve a failure at the point if happens. The first one is to increase
    // the value of kScalingFactor but this approach is not very accurate. The second way is to
    // use rocksdb::EventListener to retrieve CompactionJobInfo.info.stats.num_input_records and
    // to measure it with the number of records in regular DB via TableProperties::num_entries,
    // see VerifyTableProperties() for an example.
    ASSERT_LE(static_cast<double>(post_split_bytes_read), child_replicas_bytes_read_upper_bound);
  }
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/8295.
// Checks that slow post-split tablet compaction doesn't block that tablet's cleanup.
TEST_F(TabletSplitITest, PostSplitCompactionDoesntBlockTabletCleanup) {
  constexpr auto kNumRows = kDefaultNumRows;
  const MonoDelta kCleanupTimeout = 15s * kTimeMultiplier;

  // Keep tablets without compaction after split.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;

  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));
  auto tablet_peers =
      ASSERT_RESULT(WaitForTableActiveTabletLeadersPeers(cluster_.get(), table_->id(), 2));
  const auto first_child_tablet = tablet_peers[0]->shared_tablet_maybe_null();
  ASSERT_OK(first_child_tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  // Force compact on leader, so we can split first_child_tablet.
  ASSERT_OK(first_child_tablet->ForceManualRocksDBCompact());
  // Turn off split tablets cleanup in order to later turn it on during compaction of the
  // first_child_tablet to make sure manual compaction won't block tablet shutdown.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  ASSERT_OK(SplitTablet(ASSERT_RESULT(catalog_manager()), *first_child_tablet));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets = */ 3, /* expected_split_tablets = */ 1));

  // Simulate slow compaction, so it takes at least kCleanupTimeout * 1.5 for first child tablet
  // followers.
  const auto original_compact_flush_rate_bytes_per_sec =
      FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec;
  SetCompactFlushRateLimitBytesPerSec(
      cluster_.get(),
      first_child_tablet->GetCurrentVersionSstFilesSize() / (kCleanupTimeout.ToSeconds() * 1.5));
  // Resume post-split compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  // Turn on split tablets cleanup.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;

  // Cleanup of first_child_tablet will shutdown that tablet after deletion and we check that
  // shutdown is not stuck due to its slow post-split compaction.
  const auto wait_message =
      Format("Waiting for tablet $0 cleanup", first_child_tablet->tablet_id());
  LOG(INFO) << wait_message << "...";
  std::vector<Result<tablet::TabletPeerPtr>> first_child_tablet_peer_results;
  const auto s = WaitFor(
      [this, &first_child_tablet, &first_child_tablet_peer_results] {
        first_child_tablet_peer_results.clear();
        for (auto mini_ts : cluster_->mini_tablet_servers()) {
          auto tablet_peer_result =
              mini_ts->server()->tablet_manager()->GetTablet(first_child_tablet->tablet_id());
          if (tablet_peer_result.ok() || !tablet_peer_result.status().IsNotFound()) {
            first_child_tablet_peer_results.push_back(tablet_peer_result);
          }
        }
        return first_child_tablet_peer_results.empty();
      },
      kCleanupTimeout, wait_message);
  for (const auto& peer_result : first_child_tablet_peer_results) {
    LOG(INFO) << "Tablet peer not cleaned: "
              << (peer_result.ok() ? (*peer_result)->LogPrefix() : AsString(peer_result.status()));
  }
  ASSERT_OK(s);
  LOG(INFO) << wait_message << " - DONE";

  SetCompactFlushRateLimitBytesPerSec(cluster_.get(), original_compact_flush_rate_bytes_per_sec);
}

TEST_F(TabletSplitITest, TestLoadBalancerAndSplit) {
  constexpr auto kNumRows = kDefaultNumRows;

  // To speed up load balancing (it also processes transaction status tablets).
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_adds) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_removals) = 5;

  // Keep tablets without compaction after split.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;

  CreateSingleTablet();

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));

  ASSERT_OK(SplitTabletAndValidate(split_hash_code, kNumRows));

  auto test_table_id = ASSERT_RESULT(GetTestTableId());
  auto test_tablet_ids = ListTabletIdsForTable(cluster_.get(), test_table_id);

  // Verify that heartbeat contains flag should_disable_lb_move for all tablets of the test
  // table on each tserver to have after split.
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    auto* ts_manager = cluster_->mini_tablet_server(i)->server()->tablet_manager();

    master::TabletReportPB report;
    ts_manager->GenerateTabletReport(&report);
    for (const auto& reported_tablet : report.updated_tablets()) {
      if (test_tablet_ids.count(reported_tablet.tablet_id()) == 0) {
        continue;
      }
      ASSERT_TRUE(reported_tablet.should_disable_lb_move());
    }
  }

  // Add new tserver in to force load balancer moves.
  auto new_ts = cluster_->num_tablet_servers();
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(new_ts + 1));
  const auto new_ts_uuid = cluster_->mini_tablet_server(new_ts)->server()->permanent_uuid();

  LOG(INFO) << "Added new tserver: " << new_ts_uuid;

  // Wait for the LB run.
  const auto lb_wait_period = MonoDelta::FromMilliseconds(
      FLAGS_catalog_manager_bg_task_wait_ms * 2 + FLAGS_raft_heartbeat_interval_ms * 2);
  SleepFor(lb_wait_period);

  // Verify none test tablet replica on the new tserver.
  for (const auto& tablet : ASSERT_RESULT(GetTabletInfosForTable(test_table_id))) {
    const auto replica_map = tablet->GetReplicaLocations();
    ASSERT_TRUE(replica_map->find(new_ts_uuid) == replica_map->end())
        << "Not expected tablet " << tablet->id()
        << " to be on newly added tserver: " << new_ts_uuid;
  }

  // Verify that custom placement info is honored when tablets are split.
  const auto& blacklisted_ts = *ASSERT_NOTNULL(cluster_->mini_tablet_server(1));
  const auto blacklisted_ts_uuid = blacklisted_ts.server()->permanent_uuid();
  ASSERT_OK(cluster_->AddTServerToBlacklist(blacklisted_ts));
  LOG(INFO) << "Blacklisted tserver: " << blacklisted_ts_uuid;
  std::vector<TabletId> on_blacklisted_ts;
  std::vector<TabletId> no_replicas_on_new_ts;
  auto s = LoggedWaitFor(
      [&] {
        auto tablet_infos = GetTabletInfosForTable(test_table_id);
        if (!tablet_infos.ok()) {
          return false;
        }
        on_blacklisted_ts.clear();
        no_replicas_on_new_ts.clear();
        for (const auto& tablet : *tablet_infos) {
          auto replica_map = tablet->GetReplicaLocations();
          if (replica_map->count(new_ts_uuid) == 0) {
            no_replicas_on_new_ts.push_back(tablet->id());
          }
          if (replica_map->count(blacklisted_ts_uuid) > 0) {
            on_blacklisted_ts.push_back(tablet->id());
          }
        }
        return on_blacklisted_ts.empty() && no_replicas_on_new_ts.empty();
      },
      60s * kTimeMultiplier,
      Format(
          "Wait for all test tablet replicas to be moved from tserver $0 to $1 on master",
          blacklisted_ts_uuid, new_ts_uuid));
  ASSERT_TRUE(s.ok()) << Format(
      "Replicas are still on blacklisted tserver $0: $1\nNo replicas for tablets on new tserver "
      "$2: $3",
      blacklisted_ts_uuid, on_blacklisted_ts, new_ts_uuid, no_replicas_on_new_ts);

  ASSERT_OK(cluster_->ClearBlacklist());
  // Wait for the LB run.
  SleepFor(lb_wait_period);

  // Test tablets should not move until compaction.
  for (const auto& tablet : ASSERT_RESULT(GetTabletInfosForTable(test_table_id))) {
    const auto replica_map = tablet->GetReplicaLocations();
    ASSERT_TRUE(replica_map->find(blacklisted_ts_uuid) == replica_map->end())
        << "Not expected tablet " << tablet->id() << " to be on tserver " << blacklisted_ts_uuid
        << " that moved out of blacklist before post-split compaction completed";
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;

  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));

  ASSERT_OK(LoggedWaitFor(
      [&] {
        auto tablet_infos = GetTabletInfosForTable(test_table_id);
        if (!tablet_infos.ok()) {
          return false;
        }
        for (const auto& tablet : *tablet_infos) {
          auto replica_map = tablet->GetReplicaLocations();
          if (replica_map->find(blacklisted_ts_uuid) == replica_map->end()) {
            return true;
          }
        }
        return false;
      },
      60s * kTimeMultiplier,
      Format(
          "Wait for at least one test tablet replica on tserver that moved out of blacklist: $0",
          blacklisted_ts_uuid)));
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/4312 reproducing a deadlock
// between TSTabletManager::ApplyTabletSplit and Heartbeater::Thread::TryHeartbeat.
TEST_F(TabletSplitITest, SlowSplitSingleTablet) {
  const auto leader_failure_timeout = FLAGS_leader_failure_max_missed_heartbeat_periods *
        FLAGS_raft_heartbeat_interval_ms;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_apply_tablet_split_inject_delay_ms) = 200 * kTimeMultiplier;
  // We want heartbeater to be called during tablet split apply to reproduce deadlock bug.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_interval_ms) =
      FLAGS_TEST_apply_tablet_split_inject_delay_ms / 3;
  // We reduce FLAGS_leader_lease_duration_ms for ReplicaState::GetLeaderState to avoid always
  // reusing results from cache on heartbeat, otherwise it won't lock ReplicaState mutex.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_lease_duration_ms) =
      FLAGS_TEST_apply_tablet_split_inject_delay_ms / 2;
  // Reduce raft_heartbeat_interval_ms for leader lease to be reliably replicated.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_heartbeat_interval_ms) = FLAGS_leader_lease_duration_ms / 2;
  // Keep leader failure timeout the same to avoid flaky losses of leader with short heartbeats.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_failure_max_missed_heartbeat_periods) =
      leader_failure_timeout / FLAGS_raft_heartbeat_interval_ms;

  constexpr auto kNumRows = 50;

  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));
}

TEST_F(TabletSplitITest, SplitSystemTable) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  // Attempt splits on "sys.catalog" and "tables" system tables and verify that they fail.
  std::vector<master::TableInfoPtr> systables = {
      catalog_mgr->GetTableInfo("sys.catalog.uuid"),
      catalog_mgr->GetTableInfoFromNamespaceNameAndTableName(
          YQL_DATABASE_CQL, "system_schema", "tables")};

  for (const auto& systable : systables) {
    for (const auto& tablet : ASSERT_RESULT(systable->GetTablets())) {
     LOG(INFO) << "Splitting : " << systable->name() << " Tablet :" << tablet->id();
      // Does not really matter which hash code is passed, because it should fail
      // on table validation step.
      auto s = catalog_mgr->TEST_SplitTablet(tablet, 1 /* split_hash_code */);
      LOG(INFO) << s.ToString();
      EXPECT_TRUE(s.IsNotSupported());
      LOG(INFO) << "Split of system table failed as expected";
    }
  }
}

TEST_F(TabletSplitITest, SplitTabletDuringReadWriteLoad) {
  constexpr auto kNumTablets = 3;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_write_buffer_size) = 100_KB;

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(client::kTableName);
  workload.set_write_timeout_millis(MonoDelta(kRpcTimeout).ToMilliseconds());
  workload.set_num_tablets(kNumTablets);
  workload.set_num_read_threads(4);
  workload.set_num_write_threads(2);
  workload.set_write_batch_size(50);
  workload.set_payload_bytes(16);
  workload.set_sequential_write(true);
  workload.set_retry_on_restart_required_error(true);
  workload.set_read_only_written_keys(true);
  workload.Setup();

  const auto test_table_id = ASSERT_RESULT(GetTestTableId());

  auto peers = ASSERT_RESULT(WaitForTableActiveTabletLeadersPeers(
      cluster_.get(), test_table_id, kNumTablets));

  LOG(INFO) << "Starting workload ...";
  workload.Start();

  for (const auto& peer : peers) {
    ASSERT_OK(LoggedWaitFor(
        [&peer] -> Result<bool> {
          auto tablet = VERIFY_RESULT(peer->shared_tablet());
          const auto data_size = tablet->regular_db()->GetCurrentVersionSstFilesUncompressedSize();
          YB_LOG_EVERY_N_SECS(INFO, 5) << "Data written: " << data_size;
          size_t expected_size = (FLAGS_rocksdb_level0_file_num_compaction_trigger + 1) *
                                 FLAGS_db_write_buffer_size;
          return data_size > expected_size;
        },
        60s * kTimeMultiplier, Format("Writing data to split (tablet $0) ...", peer->tablet_id())));
  }

  DumpWorkloadStats(workload);

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  for (const auto& peer : peers) {
    const auto& source_tablet = *ASSERT_RESULT(peer->shared_tablet());
    ASSERT_OK(SplitTablet(catalog_mgr, source_tablet));
  }

  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets =*/ kNumTablets * 2));

  DumpTableLocations(catalog_mgr, client::kTableName);

  // Generate some more read/write traffic after tablets are split and after that we check data
  // for consistency and that failures rates are acceptable.
  std::this_thread::sleep_for(5s);

  LOG(INFO) << "Stopping workload ...";
  workload.StopAndJoin();

  DumpWorkloadStats(workload);

  ASSERT_NO_FATALS(CheckTableKeysInRange(workload.rows_inserted()));

  const auto insert_failure_rate = 1.0 * workload.rows_insert_failed() / workload.rows_inserted();
  const auto read_failure_rate = 1.0 * workload.rows_read_error() / workload.rows_read_ok();
  const auto read_try_again_rate = 1.0 * workload.rows_read_try_again() / workload.rows_read_ok();

  ASSERT_LT(insert_failure_rate, 0.01);
  ASSERT_LT(read_failure_rate, 0.01);
  // TODO(tsplit): lower this threshold as internal (without reaching client app) read retries
  //  implemented for split tablets.
  ASSERT_LT(read_try_again_rate, 0.1);
  ASSERT_EQ(workload.rows_read_empty(), 0);

  // TODO(tsplit): Check with different isolation levels.

  ASSERT_OK(cluster_->RestartSync());
}

namespace {

void SetSmallDbBlockSize() {
  // Set data block size low enough, so we have enough data blocks for middle key
  // detection to work correctly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 1_KB;
}

}

void TabletSplitITest::SplitClientRequestsIds(int split_depth) {
  SetSmallDbBlockSize();
  const auto kNumRows = 50 * (1 << split_depth);

  SetNumTablets(1);
  CreateTable();

  ASSERT_OK(WriteRows(kNumRows, 1));

  ASSERT_OK(CheckRowsCount(kNumRows));

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  for (int i = 0; i < split_depth; ++i) {
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
    ASSERT_EQ(peers.size(), 1 << i);
    for (const auto& peer : peers) {
      const auto tablet = peer->shared_tablet_maybe_null();
      ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      CHECK_OK(tablet->ForceManualRocksDBCompact());
      ASSERT_OK(SplitTablet(catalog_mgr, *tablet));
    }

    ASSERT_OK(WaitForTabletSplitCompletion(
        /* expected_non_split_tablets = */ 1 << (i + 1)));
  }

  Status s;
  ASSERT_OK(WaitFor([&] {
    s = ResultToStatus(WriteRows(1, 1));
    return !s.IsTryAgain();
  }, 60s * kTimeMultiplier, "Waiting for successful write"));
  ASSERT_OK(s);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/5415.
// Client knows about split parent for final tablets.
TEST_F(TabletSplitITest, SplitClientRequestsIdsDepth1) {
  SplitClientRequestsIds(1);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/5415.
// Client doesn't know about split parent for final tablets.
TEST_F(TabletSplitITest, SplitClientRequestsIdsDepth2) {
  SplitClientRequestsIds(2);
}

class TabletSplitITestSlowMaintenanceManager : public TabletSplitITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_maintenance_manager_polling_interval_ms) = 60 * 1000;
    TabletSplitITest::SetUp();
  }
};

TEST_F_EX(TabletSplitITest, SplitClientRequestsClean, TabletSplitITestSlowMaintenanceManager) {
  constexpr auto kSplitDepth = 3;
  constexpr auto kNumRows = 50 * (1 << kSplitDepth);
  constexpr auto kRetryableRequestTimeoutSecs = 1;
  SetSmallDbBlockSize();

  // Prevent periodic retryable requests cleanup by maintenance manager.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_maintenance_manager) = false;

  SetNumTablets(1);
  CreateTable();

  ASSERT_OK(WriteRows(kNumRows, 1));
  ASSERT_OK(CheckRowsCount(kNumRows));

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  LOG(INFO) << "Creating new client, id: " << client->id();

  for (int i = 0; i < kSplitDepth; ++i) {
    auto peers = ASSERT_RESULT(WaitForTableActiveTabletLeadersPeers(
        cluster_.get(), table_->id(), 1 << i));
    for (const auto& peer : peers) {
      const auto tablet = peer->shared_tablet_maybe_null();
      ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      ASSERT_OK(tablet->ForceManualRocksDBCompact());
      ASSERT_OK(SplitTablet(catalog_mgr, *tablet));
    }

    ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets =*/ 1 << (i + 1)));

    if (i == 0) {
      // This will set client's request_id_seq for tablets with split depth 1 to > 1^24 (see
      // YBClient::MaybeUpdateMinRunningRequestId) and update min_running_request_id for this
      // client at tserver side.
      auto session = client->NewSession(60s);
      ASSERT_OK(WriteRows(&this->table_, kNumRows, 1, session));
    }
  }

  auto leader_peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  // Force cleaning retryable requests on leaders of active (split depth = kSplitDepth) tablets.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = kRetryableRequestTimeoutSecs;
  SleepFor(kRetryableRequestTimeoutSecs * 1s);
  for (int i = 0; i < 2; ++i) {
    for (auto& leader_peer : leader_peers) {
      LOG(INFO) << leader_peer->LogPrefix() << "MinRetryableRequestOpId(): "
                << AsString(
                       ASSERT_RESULT(leader_peer->GetRaftConsensus())->MinRetryableRequestOpId());
      // Delay to make RetryableRequests::CleanExpiredReplicatedAndGetMinOpId (called by
      // MinRetryableRequestOpId) do delayed cleanup.
      SleepFor(kRetryableRequestTimeoutSecs * 1s);
    }
  }

  auto session = client->NewSession(60s);
  // Since client doesn't know about tablets with split depth > 1, it will set request_id_seq for
  // active tablets based on min_running_request_id on leader, but on leader it has been cleaned up.
  // So, request_id_seq will be set to 0 + 1^24 that is less than min_running_request_id on the
  // follower (at which retryable requests is not yet cleaned up).
  // This will test how follower handles getting request_id less than min_running_request_id.
  LOG(INFO) << "Starting write to active tablets after retryable requests cleanup on leaders...";
  ASSERT_OK(WriteRows(&this->table_, kNumRows, 1, session));
  LOG(INFO) << "Write to active tablets completed.";
}


TEST_F(TabletSplitITest, SplitSingleTabletWithLimit) {
  SetSmallDbBlockSize();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  const auto kSplitDepth = 3;
  const auto kNumRows = 50 * (1 << kSplitDepth);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_limit_per_table) = (1 << kSplitDepth) - 1;

  CreateSingleTablet();
  ASSERT_OK(WriteRows(kNumRows, 1));
  ASSERT_OK(CheckRowsCount(kNumRows));
  // Intents are applied asynchronously; flushing before apply leaves no SST to pick a split key.
  ASSERT_OK(WaitForTestTableIntentsApplied());

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  master::TableIdentifierPB table_id_pb;
  table_id_pb.set_table_id(table_->id());
  bool reached_split_limit = false;

  for (int i = 0; i < kSplitDepth; ++i) {
    // A load balancer leader move can transiently leave a tablet without a leader, so wait until
    // every active tablet has one, otherwise fewer tablets than expected would be split.
    auto peers = ASSERT_RESULT(WaitForTableActiveTabletLeadersPeers(
        cluster_.get(), table_->id(), 1 << i));
    bool expect_split = false;
    for (const auto& peer : peers) {
      const auto tablet = peer->shared_tablet_maybe_null();
      ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      ASSERT_OK(tablet->ForceManualRocksDBCompact());
      auto table_info = ASSERT_RESULT(catalog_mgr->FindTable(table_id_pb));

      expect_split = table_info->NumPartitions() < FLAGS_tablet_split_limit_per_table;

      if (expect_split) {
        ASSERT_OK(DoSplitTablet(catalog_mgr, *tablet));
      } else {
        const auto split_status = DoSplitTablet(catalog_mgr, *tablet);
        ASSERT_EQ(master::MasterError(split_status),
                  master::MasterErrorPB::REACHED_SPLIT_LIMIT);
        reached_split_limit = true;
      }
    }
    if (expect_split) {
      ASSERT_OK(WaitForTabletSplitCompletion(
          /* expected_non_split_tablets =*/1 << (i + 1)));
    }
  }

  ASSERT_TRUE(reached_split_limit);

  Status s;
  ASSERT_OK(WaitFor([&] {
    s = ResultToStatus(WriteRows(1, 1));
    return !s.IsTryAgain();
  }, 60s * kTimeMultiplier, "Waiting for successful write"));

  auto table_info = ASSERT_RESULT(catalog_mgr->FindTable(table_id_pb));
  ASSERT_EQ(table_info->NumPartitions(), FLAGS_tablet_split_limit_per_table);
}

TEST_F(TabletSplitITest, MaxCreateTabletsPerTs) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  SetNumTablets(3);
  CreateTable();

  auto& master = ASSERT_RESULT(GetLeaderMaster()).get();
  auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto table = catalog_mgr->GetTableInfo(table_->id());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_create_tablets_per_ts) = 1;
  ASSERT_NOK(master.tablet_split_manager().ValidateSplitCandidateTable(table));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_create_tablets_per_ts) = 2;
  ASSERT_OK(master.tablet_split_manager().ValidateSplitCandidateTable(table));
}

TEST_F(TabletSplitITest, SplitDuringReplicaOffline) {
  constexpr auto kNumRows = kDefaultNumRows;

  SetNumTablets(1);
  CreateTable();

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));

  auto rows_count = ASSERT_RESULT(CountRows(NewSession(), table_));
  ASSERT_EQ(rows_count, kNumRows);

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());

  auto source_tablet_info = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto source_tablet_id = source_tablet_info->id();

  cluster_->mini_tablet_server(0)->Shutdown();

  LOG(INFO) << "Stopped TS-1";

  ASSERT_OK(catalog_mgr->TEST_SplitTablet(source_tablet_info, split_hash_code));

  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets =*/ kDefaultNumSplitParts, /* expected_split_tablets =*/ 1,
      /* num_replicas_online =*/ 2));

  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows, kDefaultNumSplitParts, 2));

  ASSERT_OK(CheckSourceTabletAfterSplit(source_tablet_id));

  DumpTableLocations(catalog_mgr, client::kTableName);

  rows_count = ASSERT_RESULT(CountRows(NewSession(), table_));
  ASSERT_EQ(rows_count, kNumRows);

  ASSERT_OK(WriteRows(kNumRows, kNumRows + 1));

  LOG(INFO) << "Starting TS-1";

  ASSERT_OK(cluster_->mini_tablet_server(0)->Start());

  // This time we expect all replicas to be online.
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets =*/ kDefaultNumSplitParts, /* expected_split_tablets =*/ 0));

  Status s;
  ASSERT_OK_PREPEND(LoggedWaitFor([&] {
      s = CheckPostSplitTabletReplicasData(kNumRows * 2);
      return s.IsOk();
    }, 30s * kTimeMultiplier, "Waiting for TS-1 to catch up ..."), AsString(s));
}

// During apply of tablet split op, each child tablet copies the log segments from the parent. For
// each segment, the copy could either be a hard link to the parent's copy or an actual duplication
// of the segment. The below test asserts that footer of the duplicated segments is rightly formed.
TEST_F(TabletSplitITest, TestLogCopySetsCloseTimestampInFooter) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  SetNumTablets(1);
  CreateTable();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kDefaultNumRows));

  const auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto tablet = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto tablet_id = tablet->id();
  LOG(INFO) << "Source tablet id " << tablet_id;

  size_t leader_idx;
  CHECK_NOTNULL(GetLeaderForTablet(cluster_.get(), tablet_id, &leader_idx));
  const auto follower1_idx = (leader_idx + 1) % 3;
  const auto follower1_id = cluster_->mini_tablet_server(follower1_idx)->server()->permanent_uuid();
  const auto follower2_idx = (leader_idx + 2) % 3;
  const auto follower2_id = cluster_->mini_tablet_server(follower2_idx)->server()->permanent_uuid();

  cluster_->mini_tablet_server(follower1_idx)->Shutdown();
  LOG(INFO) << "Shutting down TS " << follower1_id;

  ASSERT_OK(catalog_mgr->TEST_SplitTablet(tablet, split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets = */ 2, /* expected_split_tablets = */ 1,
      /* num_replicas_online = */ 2));

  // Initiate a leader change in order to append NO_OP entry to tablet's log from the new leader.
  // We do this hoping that it would trigger the duplication of log segment while creation of the
  // child tablets once the offline TS restarts, instead of hard linking to the parent's log
  // segment. An actual copy is triggered when the split op is in the segment but not the last op.
  const auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  ASSERT_OK(StepDown(leader_peer, follower2_id, ForceStepDown::kTrue));
  // Wait for the new leader to replicate NO_OP.
  ASSERT_OK(WaitUntilTabletHasLeader(
      cluster_.get(), tablet_id, CoarseMonoClock::Now() + 5s, RequireLeaderIsReady::kTrue));
  // Now follower1_idx comes back alive, and receives the split op as well as the NO_OP, and applies
  // the split op while satisfying the condition that the split op isn't the last op in the segment.
  ASSERT_OK(cluster_->mini_tablet_server(follower1_idx)->Start());
  // Wait for the split op to be applied on the restarted TS.
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets = */ 2, /* expected_split_tablets = */ 1,
      /* num_replicas_online = */ 3));

  auto peers = ListTabletPeers(cluster_.get(), ListPeersFilter::kAll);
  for (const auto& peer : peers) {
    log::SegmentSequence segments;
    auto log_reader = ASSERT_RESULT(peer->log()->GetLogReader());
    ASSERT_OK(log_reader->GetSegmentsSnapshot(&segments));
    for (const auto& segment : segments) {
      if (segment->HasFooter()) {
        ASSERT_TRUE(segment->footer().has_close_timestamp_micros())
            << "T " << peer->tablet_id() << " P " << peer->permanent_uuid()
            << ": Expected valid close timestamp for segment with footer.";
      }
    }
  }
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/6890.
// Writes data to the tablet, splits it and then tries to do full scan with `select count(*)`
// using two different instances of YBTable one after another.
TEST_F(TabletSplitITest, DifferentYBTableInstances) {
  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();

  client::TableHandle table1, table2;
  for (auto* table : {&table1, &table2}) {
    ASSERT_OK(table->Open(client::kTableName, client_.get()));
  }

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  const auto source_tablet_id = ASSERT_RESULT(SplitTabletAndValidate(split_hash_code, kNumRows));

  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets =*/ 2));

  auto rows_count = ASSERT_RESULT(CountRows(NewSession(), table1));
  ASSERT_EQ(rows_count, kNumRows);

  rows_count = ASSERT_RESULT(CountRows(NewSession(), table2));
  ASSERT_EQ(rows_count, kNumRows);
}

TEST_F(TabletSplitITest, SplitSingleTabletLongTransactions) {
  constexpr auto kNumRows = 1000;
  constexpr auto kNumApplyLargeTxnBatches = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) =
      kNumRows / kNumApplyLargeTxnBatches;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 1;

  // Write enough rows to trigger the large transaction apply path with kNumApplyLargeTxnBatches
  // batches. Wait for post split compaction and validate data before returning.
  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows, /* wait_for_intents */ false));

  // At this point, post split compaction has happened, and no apply intent task iterations have
  // run. If post-split compaction has improperly handled ApplyTransactionState present in
  // regulardb, e.g. by deleting it, then upon restart, one or both of the new child subtablets will
  // lose all unapplied data.
  ASSERT_OK(cluster_->RestartSync());

  // If we did not lose any large transaction apply data during post-split compaction, then we
  // should have all rows present in the database.
  EXPECT_OK(CheckRowsCount(kNumRows));
}

TEST_F(TabletSplitITest, StartHintedElectionForChildTablets) {
  const auto leader_failure_timeout = FLAGS_leader_failure_max_missed_heartbeat_periods *
      FLAGS_raft_heartbeat_interval_ms;
  CreateSingleTablet();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_election_when_fail_detected) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_send_hinted_election) = true;
  const auto hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kDefaultNumRows));
  const auto tablet_id = ASSERT_RESULT(SplitSingleTablet(hash_code));
  // Waiting for enough time for the leader failure.
  SleepFor(MonoDelta::FromMilliseconds(leader_failure_timeout) * kTimeMultiplier);
  // Child tablets shouldn't have leaders elected.
  ASSERT_EQ(ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id()).size(), 0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_send_hinted_election) = false;
  // Waiting for hinted election on 2 child tablets.
  ASSERT_OK(WaitForTableNumActiveLeadersPeers(/* expected_leaders = */ 2));
}

class TabletSplitYedisTableTest : public integration_tests::RedisTableTestBase {
 protected:
  int num_tablets() override { return 1; }
};

TEST_F(TabletSplitYedisTableTest, BlockSplittingYedisTablet) {
  constexpr int kNumRows = 10000;

  for (int i = 0; i < kNumRows; ++i) {
    PutKeyValue(Format("$0", i), Format("$0", i));
  }

  for (const auto& peer : ListTableActiveTabletPeers(mini_cluster(), table_->id())) {
    ASSERT_OK(ASSERT_RESULT(peer->shared_tablet())
                  ->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  }

  for (const auto& peer : ListTableActiveTabletLeadersPeers(mini_cluster(), table_->id())) {
    auto catalog_manager = &CHECK_NOTNULL(
        ASSERT_RESULT(this->mini_cluster()->GetLeaderMiniMaster()))->catalog_manager();

    auto s = DoSplitTablet(catalog_manager, *peer->shared_tablet_maybe_null());
    EXPECT_NOK(s);
    EXPECT_TRUE(s.IsNotSupported()) << s.ToString();
  }
}

class AutomaticTabletSplitITest : public TabletSplitITest {
 public:
  void SetUp() override {
    // This value must be set before calling TabletSplitITest::SetUp(), since it is copied into a
    // variable in TServerMetricsHeartbeatDataProvider.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) = 100;
    TabletSplitITest::SetUp();

    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 0; // no limit
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = 0; // no limit
  }

 protected:
  Status FlushAllTabletReplicas(const TabletId& tablet_id, const TableId& table_id) {
    // Wait for the write transaction to move from intents db to regular db on each peer before
    // trying to flush.
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_id)) {
      if (peer->tablet_id() == tablet_id) {
        RETURN_NOT_OK(WaitFor([&]() {
          // This tablet might has been shut down or in the process of shutting down.
          // Thus, we need to check whether shared_tablet is nullptr or not
          // TEST_CountIntent return non ok status also means shutdown has started.
          const auto tablet = peer->shared_tablet_maybe_null();
          if (!tablet) {
            return true;
          }
          auto result = tablet->transaction_participant()->TEST_CountIntents();
          return !result.ok() || result->num_intents == 0;
        }, 30s, "Did not apply write transactions from intents db in time."));

        if (peer->IsShutdownStarted()) {
          return STATUS(NotFound, "The tablet has been shut down.");
        }
        RETURN_NOT_OK(VERIFY_RESULT(peer->shared_tablet())
                          ->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      }
    }
    return Status::OK();
  }

  Status CreateAndAutomaticallySplitSingleTablet(int num_rows_per_batch, int* key) {
    CreateSingleTablet();

    const auto threshold = static_cast<size_t>(
        ANNOTATE_UNPROTECTED_READ(FLAGS_tablet_split_low_phase_size_threshold_bytes));
    size_t current_size = 0;
    while (current_size <= threshold) {
      RETURN_NOT_OK(WriteRows(num_rows_per_batch, *key));
      *key += num_rows_per_batch;
      auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
      LOG(INFO) << "Active peers: " << peers.size();
      if (peers.size() == 2) {
        for (const auto& peer : peers) {
          const auto tablet = peer->shared_tablet_maybe_null();
          SCHECK_NOTNULL(tablet.get());

          // Since we've disabled compactions, each post-split subtablet should be larger than the
          // split size threshold.
          auto peer_size = tablet->GetCurrentVersionSstFilesSize();
          EXPECT_GE(peer_size, threshold);
        }
        break;
      } else if (peers.size() != 1) {
        return STATUS_FORMAT(IllegalState, "Expected number of peers: 1, actual: $0", peers.size());
      }
      const auto leader_peer = peers.at(0);

      // Flush all replicas of this shard to ensure that even if the leader changed we will be in a
      // state where yb-master should initiate a split.
      auto status = FlushAllTabletReplicas(leader_peer->tablet_id(), table_->id());
      if (status.IsNotFound()) {
        // The parent tablet has been shut down, which means tablet split is triggered.
        break;
      }
      RETURN_NOT_OK(status);

      // 1. If shared_tablet is nullptr, it means peer has shut down and split happened.
      // 2. If shared_tablet hasn't been reset, but RocksDB has been shut down,
      //    shared_tablet->GetCurrentVersionSstFilesSize() will return 0 as default.
      //    Then next loop of inserting and flush, the code will detect splitting
      //    happen and break the loop. Thus, we don't need to handle it here.
      const auto tablet = leader_peer->shared_tablet_maybe_null();
      if (tablet) {
        current_size = tablet->GetCurrentVersionSstFilesSize();
      } else {
        break;
      }
    }

    return WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2);
  }

  Status CompactTablet(const string& tablet_id) {
    auto peers = ListTabletPeers(cluster_.get(), [&tablet_id](auto peer) {
      return peer->tablet_id() == tablet_id;
    });
    for (const auto& peer : peers) {
      const auto tablet = peer->shared_tablet_maybe_null();
      RETURN_NOT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      CHECK_OK(tablet->ForceManualRocksDBCompact());
    }
    return Status::OK();
  }

  void SleepForBgTaskIters(int num_iters) {
    std::this_thread::sleep_for(1ms *
        (FLAGS_catalog_manager_bg_task_wait_ms * num_iters +
         FLAGS_tserver_heartbeat_metrics_interval_ms));
    std::this_thread::sleep_for((FLAGS_catalog_manager_bg_task_wait_ms * num_iters +
                                FLAGS_tserver_heartbeat_metrics_interval_ms) * 1ms);
  }
};

class AutomaticTabletSplitExternalMiniClusterITest : public TabletSplitExternalMiniClusterITest {
 public:
  void SetFlags() override {
    TabletSplitITestBase<ExternalMiniCluster>::SetFlags();
    for (const auto& master_flag : {
              "--enable_automatic_tablet_splitting=true",
              "--outstanding_tablet_split_limit=5",
          }) {
      mini_cluster_opt_.extra_master_flags.push_back(master_flag);
    }
  }
};

TEST_F(AutomaticTabletSplitITest, AutomaticTabletSplitting) {
  constexpr int kNumRowsPerBatch = 1000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 100_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  int key = 1;
  ASSERT_OK(CreateAndAutomaticallySplitSingleTablet(kNumRowsPerBatch, &key));

  // Since compaction is off, the tablets should not be further split since they won't have had
  // their post split compaction. Assert this is true by tripling the number of keys written and
  // seeing the number of tablets not grow.
  auto triple_keys = key * 2;
  while (key < triple_keys) {
    ASSERT_OK(WriteRows(kNumRowsPerBatch, key));
    key += kNumRowsPerBatch;
  }
  // TODO(#13426): We should find a faster way to check that splitting has not occurred. We
  // currently waste 40 * kTimeMultiplier for each of these checks, and we use these checks
  // frequently throughout our tests.
  ASSERT_NOK(WaitForTabletSplitCompletion(
      3,                  // expected_non_split_tablets
      0,                  // expected_split_tablets (default)
      0,                  // num_replicas_online (default)
      client::kTableName, // table (default)
      false));            // core_dump_on_failure
}

TEST_F(AutomaticTabletSplitITest, IsTabletSplittingComplete) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(1000));

  auto master_admin_proxy = std::make_unique<master::MasterAdminProxy>(
      proxy_cache_.get(), client_->GetMasterLeaderAddress());

  // No splits at the beginning.
  ASSERT_TRUE(ASSERT_RESULT(IsSplittingComplete(master_admin_proxy.get(),
                                                false /* wait_for_parent_deletion */)));

  // Create a split task by pausing when trying to get split key. IsTabletSplittingComplete should
  // include this ongoing task.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  std::this_thread::sleep_for(FLAGS_catalog_manager_bg_task_wait_ms * 2ms);
  ASSERT_FALSE(ASSERT_RESULT(IsSplittingComplete(master_admin_proxy.get(),
                                                 false /* wait_for_parent_deletion */)));

  // Now let the split occur on master but not tserver.
  // IsTabletSplittingComplete should include splits that are only complete on master.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = false;
  ASSERT_FALSE(ASSERT_RESULT(IsSplittingComplete(master_admin_proxy.get(),
                                                 false /* wait_for_parent_deletion */)));

  // Verify that the split finishes, and that IsTabletSplittingComplete returns true (even though
  // compactions are not done) if wait_for_parent_deletion is false .
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 0;
  ASSERT_OK(WaitForTabletSplitCompletion(2 /* expected_non_split_tablets */,
                                         1 /* expected_split_tablets */));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(IsSplittingComplete(master_admin_proxy.get(),
                                             false /* wait_for_parent_deletion */));
  }, MonoDelta::FromMilliseconds(FLAGS_catalog_manager_bg_task_wait_ms * 2),
    "IsTabletSplittingComplete did not return true."));

  // Re-enable deletion of children and check that IsTabletSplittingComplete returns true if
  // wait_for_parent_deletion is true.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;
  ASSERT_OK(WaitForTabletSplitCompletion(2));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(IsSplittingComplete(master_admin_proxy.get(),
                                             true /* wait_for_parent_deletion */));
  }, MonoDelta::FromMilliseconds(FLAGS_catalog_manager_bg_task_wait_ms * 2),
    "IsTabletSplittingComplete did not return true."));
}

// This test tests both FLAGS_enable_automatic_tablet_splitting and the DisableTabletSplitting API
// (which temporarily disables splitting).
TEST_F(AutomaticTabletSplitITest, DisableTabletSplitting) {
  // Must disable splitting for at least as long as we wait in WaitForTabletSplitCompletion.
  const auto kExtraSleepDuration = 5s * kTimeMultiplier;
  const auto kDisableDuration = split_completion_timeout_sec_ + kExtraSleepDuration;
  const std::string kSplitDisableFeatureName = "DisableTabletSplittingTest";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(1000));

  // Splitting should fail while FLAGS_enable_automatic_tablet_splitting is false.
  ASSERT_NOK(WaitForTabletSplitCompletion(
      2,                  // expected_non_split_tablets
      0,                  // expected_split_tablets (default)
      0,                  // num_replicas_online (default)
      client::kTableName, // table (default)
      false));            // core_dump_on_failure

  auto master_admin_proxy = std::make_unique<master::MasterAdminProxy>(
      proxy_cache_.get(), client_->GetMasterLeaderAddress());
  rpc::RpcController controller;
  controller.set_timeout(kRpcTimeout);

  master::DisableTabletSplittingRequestPB disable_req;
  disable_req.set_disable_duration_ms(kDisableDuration.ToMilliseconds());
  disable_req.set_feature_name(kSplitDisableFeatureName);
  master::DisableTabletSplittingResponsePB disable_resp;
  ASSERT_OK(master_admin_proxy->DisableTabletSplitting(disable_req, &disable_resp, &controller));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  // Splitting should not occur while it is temporarily disabled.
  ASSERT_NOK(WaitForTabletSplitCompletion(
      2,                  // expected_non_split_tablets
      0,                  // expected_split_tablets (default)
      0,                  // num_replicas_online (default)
      client::kTableName, // table (default)
      false));            // core_dump_on_failure

  // Sleep until the splitting is no longer disabled (we already waited for
  // split_completion_timeout_sec_ seconds in the previous step).
  std::this_thread::sleep_for(kExtraSleepDuration);
  // Splitting should succeed once the delay has expired and FLAGS_enable_automatic_tablet_splitting
  // is true.
  ASSERT_OK(WaitForTabletSplitCompletion(2));
}

// TODO(tsplit): AutomaticTabletSplitITest.TabletSplitHasClusterReplicationInfo was removed because
// there's no guarantee that required functionality is covered by this test. A separate issue #14801
// as created to track a new unit test for ShouldSplitValidCandidate() only.
// This comment should be removed in the context of that new issue.

TEST_F(AutomaticTabletSplitITest, AutomaticTabletSplittingWaitsForAllPeersCompacted) {
  constexpr auto kNumRowsPerBatch = 1000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 100_KB;
  // Disable post split compaction
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  // Disable automatic compactions
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();

  int key = 1;
  ASSERT_OK(CreateAndAutomaticallySplitSingleTablet(kNumRowsPerBatch, &key));

  const auto tablet_ids = ListActiveTabletIdsForTable(cluster_.get(), table_->id());
  ASSERT_EQ(tablet_ids.size(), 2);
  auto expected_num_tablets = 2;

  // Compact peers one by one and ensure a tablet is not split until all peers are compacted
  for (const auto& tablet_id : tablet_ids) {
    auto peers = ListTabletPeers(cluster_.get(), [&tablet_id](auto peer) {
      return peer->tablet_id() == tablet_id;
    });
    ASSERT_EQ(peers.size(), FLAGS_replication_factor);
    for (const auto& peer : peers) {
      // We shouldn't have split this tablet yet since not all peers are compacted yet
      EXPECT_EQ(
        ListTableActiveTabletPeers(cluster_.get(), table_->id()).size(),
        expected_num_tablets * FLAGS_replication_factor);

      // Force a manual rocksdb compaction on the peer tablet and wait for it to complete
      const auto tablet = peer->shared_tablet_maybe_null();
      ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
      ASSERT_OK(tablet->ForceManualRocksDBCompact());
      ASSERT_OK(LoggedWaitFor(
        [peer]() -> Result<bool> {
          return peer->tablet_metadata()->rocksdb_parent_data_compacted();
        },
        15s * kTimeMultiplier,
        "Wait for post tablet split compaction to be completed for peer: " + peer->tablet_id()));

      // Write enough data to get the tablet into a state where it's large enough for a split
      int64_t current_size = 0;
      while (current_size <= FLAGS_tablet_split_low_phase_size_threshold_bytes) {
        ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch, key));
        key += kNumRowsPerBatch;
        auto current_size_res = GetMinSstFileSizeAmongAllReplicas(tablet_id);
        if (!current_size_res.ok()) {
          break;
        }
        current_size = current_size_res.get();
      }

      // Wait for a potential split to get triggered
      std::this_thread::sleep_for(
        2 * (FLAGS_catalog_manager_bg_task_wait_ms * 2ms + FLAGS_raft_heartbeat_interval_ms * 2ms));
    }

    // Now that all peers have been compacted, we expect this tablet to get split.
    ASSERT_OK(
      WaitForTabletSplitCompletion(++expected_num_tablets));
  }
}


TEST_F(AutomaticTabletSplitITest, PrioritizeLargeTablets) {
  constexpr int kNumRowsBase = 3000;
  constexpr int kNumExtraRowsPerTable = 100;
  constexpr int kNumTables = 5;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  // Disable automatic compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();
  // Disable post split compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;

  // Disable splitting until all data has been written.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;

  // Create tables with 1 tablet each.
  client::TableHandle tables[kNumTables];
  auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  for (int i = 0; i < kNumTables; ++i) {
    auto table_name = client::YBTableName(YQL_DATABASE_CQL,
                                          "my_keyspace",
                                          "table_" + std::to_string(i));
    client::kv_table_test::CreateTable(
        client::Transactional(true), 1 /* num_tablets */, client_.get(), &tables[i], table_name);
    ASSERT_OK(WriteRowsAndFlush(&tables[i], kNumRowsBase + i * kNumExtraRowsPerTable));

    const auto peers = ListTableActiveTabletPeers(cluster_.get(), tables[i]->id());
    ASSERT_EQ(peers.size(), 3);

    // Wait for SST file sizes to be updated on the master (via a metrics heartbeat) before enabling
    // splitting (otherwise we might split a tablet which is not the largest tablet).
    auto tablet = ASSERT_RESULT(catalog_mgr->GetTabletInfo(peers[0]->tablet_id()));
    ASSERT_OK(WaitFor([&]() {
      auto drive_info = tablet->GetLeaderReplicaDriveInfo();
      if (!drive_info.ok()) {
        return false;
      }
      if (drive_info->sst_files_size > 0) {
        LOG(INFO) << Format("Peer size: $0. Tablet id: $1.",
            drive_info->sst_files_size, tablet->tablet_id());
        return true;
      }
      return false;
    }, 10s, "Wait for tablet heartbeat."));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  for (int i = kNumTables - 1; i >= 0; --i) {
    ASSERT_OK(WaitForTabletSplitCompletion(
        2,                   // expected_non_split_tablets
        0,                   // expected_split_tablets (default)
        0,                   // num_replicas_online (default)
        tables[i]->name())); // table (default)
    // Compact so that other splits can proceed.
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), tables[i]->id())) {
      ASSERT_OK(ASSERT_RESULT(peer->shared_tablet())->ForceManualRocksDBCompact());
    }
  }
}

TEST_F(AutomaticTabletSplitITest, PrioritizeLowPhaseTablets) {
  constexpr uint32_t kLowPhaseRows = 1000;
  constexpr uint32_t kHighPhaseRowsPerTserver = 3000;
  // Enough of a gap that a size based ordering would clearly pick the high phase tablet first.
  constexpr uint64_t kSizeGapFactor = 2;

  const auto num_tservers = cluster_->num_tablet_servers();

  // A table with a single tablet has fewer than one tablet per node, so it is in the low phase. A
  // table with one tablet per node falls through to the high phase.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_shard_count_per_node) = 24;
  // The high phase threshold sits above the low phase tablet's size and below the high phase
  // tablets', so each table qualifies only under its own phase's threshold.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 10_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_size_threshold_bytes) = 32_KB;

  // Allow only one outstanding split, so only one table can split and ordering decides which.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = 1;

  // Keep tablet sizes stable, and leave the split parent holding its slot so that the high phase
  // table cannot split while the low phase split is still outstanding.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;

  // Load all of the data before any splitting happens.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  client::TableHandle low_phase_table;
  const auto low_phase_table_name =
      client::YBTableName(YQL_DATABASE_CQL, "my_keyspace", "low_phase_table");
  client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 1 /* num_tablets */, client_.get(), &low_phase_table,
      low_phase_table_name);
  ASSERT_OK(WriteRowsAndFlush(&low_phase_table, kLowPhaseRows));

  client::TableHandle high_phase_table;
  const auto high_phase_table_name =
      client::YBTableName(YQL_DATABASE_CQL, "my_keyspace", "high_phase_table");
  client::kv_table_test::CreateTable(
      client::Transactional::kTrue, narrow_cast<int>(num_tservers), client_.get(),
      &high_phase_table, high_phase_table_name);
  ASSERT_OK(WriteRowsAndFlush(
      &high_phase_table, narrow_cast<uint32_t>(kHighPhaseRowsPerTserver * num_tservers)));

  // Wait for the master to learn the tablet sizes via the metrics heartbeat. Wait for the size
  // gap itself rather than for any size at all, so that a partially reported set of sizes is
  // retried instead of failing the assertion below.
  auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  uint64_t low_phase_size = 0;
  uint64_t largest_high_phase_size = 0;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    low_phase_size = 0;
    largest_high_phase_size = 0;
    const auto largest_tablet_size = [&](const client::TableHandle& table) -> Result<uint64_t> {
      uint64_t largest = 0;
      for (const auto& tablet :
           VERIFY_RESULT(catalog_mgr->GetTableInfo(table->id())->GetTablets())) {
        // A tablet whose leader has not reported yet is skipped; the size gap below is what
        // decides when this wait is done.
        auto drive_info = tablet->GetLeaderReplicaDriveInfo();
        if (drive_info.ok()) {
          largest = std::max(largest, drive_info->sst_files_size);
        }
      }
      return largest;
    };
    // Candidacy also needs every replica reported RUNNING to the master, which can lag the
    // leader's size report.
    const auto has_candidate = [&](const client::TableHandle& table) -> Result<bool> {
      for (const auto& tablet :
           VERIFY_RESULT(catalog_mgr->GetTableInfo(table->id())->GetTablets())) {
        auto drive_info = tablet->GetLeaderReplicaDriveInfo();
        if (drive_info.ok() && catalog_mgr->ShouldSplitValidCandidate(*tablet, *drive_info).ok()) {
          return true;
        }
      }
      return false;
    };
    low_phase_size = VERIFY_RESULT(largest_tablet_size(low_phase_table));
    largest_high_phase_size = VERIFY_RESULT(largest_tablet_size(high_phase_table));
    return low_phase_size > 0 && low_phase_size * kSizeGapFactor < largest_high_phase_size &&
           VERIFY_RESULT(has_candidate(low_phase_table)) &&
           VERIFY_RESULT(has_candidate(high_phase_table));
  }, 30s * kTimeMultiplier,
     "Wait for the low phase tablet to be clearly smaller than the largest high phase tablet "
     "and for both tables to have a split candidate."));

  LOG(INFO) << Format("Low phase tablet size: $0. Largest high phase tablet size: $1.",
                      low_phase_size, largest_high_phase_size);
  // Ordering by size alone would pick the high phase tablet first, so the low phase tablet
  // splitting first is only evidence of phase priority while it is the smaller of the two.
  ASSERT_LT(low_phase_size * kSizeGapFactor, largest_high_phase_size);

  // Each table must contribute at least one candidate, and every candidate it does contribute must
  // be in the phase this test assumes, or the ordering assertions below prove nothing. Hash
  // sharding may leave a tablet without rows; such a tablet is legitimately not a candidate.
  const auto assert_phase = [&](const client::TableHandle& table, master::SplitPhase expected) {
    size_t num_candidates = 0;
    for (const auto& tablet :
         ASSERT_RESULT(catalog_mgr->GetTableInfo(table->id())->GetTablets())) {
      const auto drive_info = ASSERT_RESULT(tablet->GetLeaderReplicaDriveInfo());
      const auto phase = catalog_mgr->ShouldSplitValidCandidate(*tablet, drive_info);
      if (phase.ok()) {
        ASSERT_EQ(*phase, expected);
        ++num_candidates;
      }
    }
    ASSERT_GT(num_candidates, 0) << "No split candidate for " << table->name().table_name();
  };
  assert_phase(low_phase_table, master::SplitPhase::kLow);
  assert_phase(high_phase_table, master::SplitPhase::kHigh);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  // The smaller low phase tablet is split first.
  ASSERT_OK(WaitForTabletSplitCompletion(2, 0, 0, low_phase_table_name));

  // The larger high phase table does not split while the low phase split holds the only slot.
  // Read the master's view rather than refreshing the client's partitions: RefreshPartitions is
  // asynchronous and its callback can outlive the table handle, which crashes during teardown.
  SleepForBgTaskIters(2);
  ASSERT_EQ(
      ASSERT_RESULT(catalog_mgr->GetTableInfo(high_phase_table->id())->GetTablets()).size(),
      num_tservers);
}

// This test verifies that a tablet only splits if it has at least much SST data as the split
// threshold for the current phase.
TEST_F(AutomaticTabletSplitITest, AutomaticTabletSplittingMultiPhase) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 10_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_size_threshold_bytes) = 20_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_force_split_threshold_bytes) = 30_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_shard_count_per_node) = 2;
  // Disable automatic compactions, but continue to allow manual compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();
  // Disable post split compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  auto master_admin_proxy = std::make_unique<master::MasterAdminProxy>(
      proxy_cache_.get(), client_->GetMasterLeaderAddress());

  SetNumTablets(1);
  CreateTable();

  int key = 1;
  size_t num_tablets = 0;
  const auto num_tservers = cluster_->num_tablet_servers();

  auto enable_splitting_and_wait_for_completion = [&]() -> Status {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
    SleepForBgTaskIters(2);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    LOG(INFO) << "Waiting for tablet splitting";
    RETURN_NOT_OK(WaitFor([&]() -> Result<bool> {
      return IsSplittingComplete(master_admin_proxy.get(), false /* wait_for_parent_deletion */);
    }, 30s * kTimeMultiplier, "Wait for IsTabletSplittingComplete"));
    LOG(INFO) << "Tablet splitting is complete";
    return Status::OK();
  };

  auto test_phase = [&](
      int num_rows_per_batch, size_t tablet_leaders_per_node_limit, uint64_t split_threshold_bytes,
      uint64_t next_threshold_bytes) {
    // At this point, no tablet should have enough data to split since each tablet should have
    // ~split_threshold_bytes of data from the previous round (or 0 bytes for the low phase), which
    // is less than this round's split_threshold_bytes. Verify that they do not split.
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
      ASSERT_LT(
          ASSERT_RESULT(peer->shared_tablet())->GetCurrentVersionSstFilesSize(),
          split_threshold_bytes);
    }
    ASSERT_OK(enable_splitting_and_wait_for_completion());
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
      ASSERT_FALSE(ASSERT_RESULT(peer->shared_tablet())->MayHaveOrphanedPostSplitData());
    }

    // Write data until we hit tablet_count_per_node_limit tablet leaders per node. We should not
    // have more than next_threshold_bytes in any tablet at any time in this phase.
    do {
      ASSERT_OK(WriteRowsAndFlush(num_rows_per_batch, key));
      key += num_rows_per_batch;

      // Give splitting a chance to run, then wait for any splits to complete.
      ASSERT_OK(enable_splitting_and_wait_for_completion());

      vector<tablet::TabletPeerPtr> split_peers;
      std::unordered_map<TabletId, uint64_t> max_split_peer_size;
      for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
        auto peer_size = ASSERT_RESULT(peer->shared_tablet())->GetCurrentVersionSstFilesSize();
        auto tablet_id = peer->tablet_id();
        LOG(INFO) << Format("Tablet peer: $0 on tserver $1 with size $2 (before compaction).",
            tablet_id, peer->permanent_uuid(), peer_size);

        ASSERT_LT(peer_size, next_threshold_bytes);
        if (ASSERT_RESULT(peer->shared_tablet())->MayHaveOrphanedPostSplitData()) {
          max_split_peer_size[tablet_id] = std::max(max_split_peer_size[tablet_id], peer_size);
          split_peers.push_back(peer);
        }
      }

      // Verify that any tablet that split has at least one peer with greater than
      // split_threshold_bytes of SST files. Not all peers are necessarily larger than
      // split_threshold_bytes, only the leader at the time of the split.
      // Note that the tablet would not have compacted away the parent's data since automatic
      // compactions are off, so we expect this verification to pass with certainty.
      for (const auto& [tablet_id, peer_size] : max_split_peer_size) {
        ASSERT_GE(peer_size, split_threshold_bytes)
            << Format("No peer of tablet $0 has enough data to split.", tablet_id);
      }

      // Compact the tablets that split so they can split again in the next iteration.
      for (const auto& peer : split_peers) {
        ASSERT_OK(ASSERT_RESULT(peer->shared_tablet())->ForceManualRocksDBCompact());
      }

      // Return once we hit the tablet leader count limit for this phase.
      num_tablets = ListActiveTabletIdsForTable(cluster_.get(), table_->id()).size();
      LOG(INFO) << "Num tablets: " << num_tablets;
    } while (num_tablets / num_tservers < tablet_leaders_per_node_limit);
  };

  LOG(INFO) << "Starting low phase test.";
  test_phase(
    /* kNumRowsPerBatch */ 100,
    /* tablet_count_limit */ FLAGS_tablet_split_low_phase_shard_count_per_node,
    /* split_threshold_bytes */ FLAGS_tablet_split_low_phase_size_threshold_bytes,
    /* next_threshold_bytes */ FLAGS_tablet_split_high_phase_size_threshold_bytes);

  // Assert that we are now in the high phase.
  ASSERT_EQ(num_tablets / num_tservers, FLAGS_tablet_split_low_phase_shard_count_per_node);

  // Using a higher number of rows per batch now that we have more tablets to speed up the test.
  LOG(INFO) << "Starting high phase test.";
  test_phase(
    /* kNumRowsPerBatch */ 200,
    /* tablet_count_limit */ FLAGS_tablet_split_high_phase_shard_count_per_node,
    /* split_threshold_bytes */ FLAGS_tablet_split_high_phase_size_threshold_bytes,
    /* next_threshold_bytes */ FLAGS_tablet_force_split_threshold_bytes);

  // Assert that we are now in the force-split phase.
  ASSERT_EQ(num_tablets / num_tservers, FLAGS_tablet_split_high_phase_shard_count_per_node);

  LOG(INFO) << "Starting force-split phase test.";
  test_phase(
    /* kNumRowsPerBatch */ 500,
    /* tablet_count_limit */ FLAGS_tablet_split_high_phase_shard_count_per_node + 1,
    /* split_threshold_bytes */ FLAGS_tablet_force_split_threshold_bytes,
    /* next_threshold_bytes */ FLAGS_tablet_force_split_threshold_bytes + 30_KB);
}

TEST_F(AutomaticTabletSplitITest, LimitNumberOfOutstandingTabletSplits) {
  constexpr int kNumRowsPerBatch = 1000;
  constexpr int kTabletSplitLimit = 3;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_size_threshold_bytes) = 0;
  // Log every DoSplitting pass.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_rejected_candidates_log_interval_secs) = 0;

  // Limit the number of tablet splits.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = kTabletSplitLimit;
  // Start with candidate processing off.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  // Randomly fail a percentage of tablet splits to ensure that failed splits get removed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = IsTsan() ? 0.1 : 0.2;

  // Create a table with kTabletSplitLimit tablets.
  int num_tablets = kTabletSplitLimit;
  SetNumTablets(num_tablets);
  CreateTable();
  // Add some data.
  ASSERT_OK(WriteRows(kNumRowsPerBatch, 1));

  StringWaiterLogSink outstanding_limit_log_sink("Outstanding split limit");

  // Main test loop:
  // Each loop we will split kTabletSplitLimit tablets with post split compactions disabled.
  // We will then wait until we have that many tablets split, at which point we will reenable post
  // split compactions.
  // We will then wait until the post split compactions are done, then repeat.
  auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  for (int split_round = 0; split_round < 3; ++split_round) {
    for (const auto& peer : peers) {
      // Flush other replicas of this shard to ensure that even if the leader changed we will be in
      // a state where yb-master should initiate a split.
      ASSERT_OK(FlushAllTabletReplicas(peer->tablet_id(), table_->id()));
    }

    // Keep tablets without compaction after split.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;
    // Enable splitting.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

    ASSERT_OK(WaitForTabletSplitCompletion(num_tablets + kTabletSplitLimit));
    // Ensure that we don't split any more tablets.
    SleepForBgTaskIters(2);
    ASSERT_NOK(WaitForTabletSplitCompletion(
        num_tablets + kTabletSplitLimit + 1,  // expected_non_split_tablets
        0,                                    // expected_split_tablets (default)
        0,                                    // num_replicas_online (default)
        client::kTableName,                   // table (default)
        false));                              // core_dump_on_failure

    // Pause any more tablet splits.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    // Reenable post split compaction, wait for this to complete so next tablets can be split.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;

    ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));

    peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
    num_tablets = narrow_cast<int32_t>(peers.size());

    // There should be kTabletSplitLimit initial tablets + kTabletSplitLimit new tablets per loop.
    EXPECT_EQ(num_tablets, (split_round + 2) * kTabletSplitLimit);
  }

  // From split_round 1 onward, more tablets are splittable than kTabletSplitLimit allows, so some
  // should get rejected.
  EXPECT_GE(outstanding_limit_log_sink.GetEventCount(), 1);

  // TODO (jhe) For now we need to manually delete the cluster otherwise the cluster verifier can
  // get stuck waiting for tablets that got registered but whose tablet split got cancelled by
  // FLAGS_TEST_fail_tablet_split_probability.
  // We should either have a way to wait for these tablets to get split, or have a way to delete
  // these tablets in case a tablet split fails.
  cluster_->Shutdown();
}

TEST_F(AutomaticTabletSplitITest, LimitNumberOfOutstandingTabletSplitsPerTserver) {
  constexpr int kNumRowsPerBatch = 2000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 10000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 1.0;
  // Need to disable load balancing until the first tablet is split, otherwise it might end up
  // being overreplicated on 4 tservers when we split, resulting in the split children being on 4
  // tservers.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(5));

  SetNumTablets(2);
  CreateTable();

  auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto table_info = catalog_mgr->GetTableInfo(table_->id());

  // Flush to ensure an SST file is generated so splitting can occur.
  // One of the tablets (call it A) should be automatically split after the flush. Since RF=3 and we
  // have 5 tservers, the other tablet (B) must share at least one tserver with A. Since we limit
  // the number of outstanding splits on a tserver to 1, B should not be split (since that would
  // result in two outstanding splits on the tserver that hosted a replica of A and B).
  ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch));

  // Check that no more than 1 split task is created (the split task should be counted as an
  // ongoing split).
  SleepForBgTaskIters(4);
  int num_split_tasks = 0;
  for (const auto& task : table_info->GetTasks()) {
    // These tasks will retry automatically until they succeed or fail.
    if (task->type() == server::MonitoredTaskType::kGetTabletSplitKey ||
        task->type() == server::MonitoredTaskType::kSplitTablet) {
      ++num_split_tasks;
    }
  }
  ASSERT_EQ(num_split_tasks, 1);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = false;

  // Check that non-running child tablets count against the per-tserver split limit, and so only
  // one split is triggered.
  SleepForBgTaskIters(4);
  ASSERT_EQ(table_info->TabletCount(), 3);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 0.0;

  ASSERT_OK(WaitForTabletSplitCompletion(3));
  ASSERT_NOK(WaitForTabletSplitCompletion(
      4,                                    // expected_non_split_tablets
      0,                                    // expected_split_tablets (default)
      0,                                    // num_replicas_online (default)
      client::kTableName,                   // table (default)
      false));                              // core_dump_on_failure

  // Add a 6th tserver. Tablet B should be load balanced onto the three tservers that do not have
  // replicas of tablet A, and should subsequently split. Note that the children of A should remain
  // on the same 3 tservers as A, since we don't move compacting tablets (this is important to
  // ensure that there are no ongoing splits on the 3 tservers that B is on).
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(6));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = true;
  ASSERT_OK(WaitFor([&]() {
    std::unordered_set<std::string> seen_tservers;
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
      seen_tservers.insert(peer->permanent_uuid());
    }
    LOG(INFO) << "seen_tservers.size(): " <<  seen_tservers.size();
    return seen_tservers.size() == 6;
  }, 30s * kTimeMultiplier, "Did not load balance in time."));

  ASSERT_OK(WaitForTabletSplitCompletion(4));
}

TEST_F(AutomaticTabletSplitITest, SizeRatio) {
  // Test for FLAGS_tablet_split_min_size_ratio.
  //
  // Create three single tablet tables of very different sizes. The ratio is applied per table, so
  // each tablet is the largest candidate of its own table and all three split. Applying the ratio
  // across every candidate instead would measure the two smaller tables against the largest one
  // and drop both. FLAGS_outstanding_tablet_split_limit is the number of tables and the split
  // children are left uncompacted, so those splits consume every slot and the set of tablets that
  // split is final.
  constexpr uint32_t kLargeRows = 8000;
  constexpr uint32_t kMediumRows = 2000;
  constexpr uint32_t kSmallRows = 1000;
  constexpr int kNumTables = 3;

  // Every table has a single tablet, so all three candidates are in the low phase and the phase
  // ordering does not come into play here.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 10000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 10_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_min_size_ratio) = 0.5;

  // A slot per table, so every candidate that survives the filter can be scheduled and the limits
  // rather than the filter are never what decides the outcome. Nothing is left over afterwards,
  // which is what makes the result below final.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = kNumTables;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = kNumTables;

  // Keep tablet sizes stable, and leave the split parents holding their slots.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;

  // Load all of the data before any splitting happens.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  const auto create_table = [&](const std::string& name, uint32_t num_rows) {
    client::TableHandle table;
    client::kv_table_test::CreateTable(
        client::Transactional::kTrue, 1 /* num_tablets */, client_.get(), &table,
        client::YBTableName(YQL_DATABASE_CQL, "my_keyspace", name));
    EXPECT_OK(WriteRowsAndFlush(&table, num_rows));
    return table;
  };
  auto large_table = create_table("large_table", kLargeRows);
  auto medium_table = create_table("medium_table", kMediumRows);
  auto small_table = create_table("small_table", kSmallRows);

  auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto num_tablets = [&](const client::TableHandle& table) -> Result<size_t> {
    return VERIFY_RESULT(catalog_mgr->GetTableInfo(table->id())->GetTablets()).size();
  };
  const auto tablet_size = [&](const client::TableHandle& table) -> Result<uint64_t> {
    const auto tablets = VERIFY_RESULT(catalog_mgr->GetTableInfo(table->id())->GetTablets());
    const auto drive_info = tablets[0]->GetLeaderReplicaDriveInfo();
    return drive_info.ok() ? drive_info->sst_files_size : 0;
  };

  // Wait for the master to learn all three sizes via the metrics heartbeat, and for the two
  // smaller tables to be far enough below the largest that a ratio applied across every candidate
  // would drop them. Sleeping for a fixed interval instead would let splitting start from a
  // partially reported set of sizes, in which case the result below proves nothing.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    const auto large = VERIFY_RESULT(tablet_size(large_table));
    const auto medium = VERIFY_RESULT(tablet_size(medium_table));
    const auto small = VERIFY_RESULT(tablet_size(small_table));
    // Each tablet must clear the phase threshold on its own, so that the ratio rather than the
    // threshold is the only thing that could exclude it.
    return small > static_cast<uint64_t>(FLAGS_tablet_split_low_phase_size_threshold_bytes) &&
           medium < FLAGS_tablet_split_min_size_ratio * large &&
           small < FLAGS_tablet_split_min_size_ratio * large;
  }, 60s * kTimeMultiplier, "Wait for the three tablet sizes the test depends on."));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  // All three split: none of them is measured against another table's candidate.
  for (const auto& table : {&large_table, &medium_table, &small_table}) {
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return VERIFY_RESULT(num_tablets(*table)) == 2;
    }, 60s * kTimeMultiplier,
       Format("Wait for $0 to split.", (*table)->name().table_name())));
  }

  // TODO(asrivastava): Investigate why cluster verification and the MetaCache destructor sometimes
  // fails with a segfault in release mode without this sleep.
  SleepFor(2s);
}

TEST_F(AutomaticTabletSplitITest, DroppedTablesExcludedFromOutstandingSplitLimit) {
  constexpr int kNumRowsPerBatch = 1000;
  constexpr int kTabletSplitLimit = 1;
  constexpr int kNumInitialTablets = 1;

  // Limit the number of tablet splits.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = kTabletSplitLimit;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  SetNumTablets(kNumInitialTablets);
  CreateTable();
  ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch));
  ASSERT_OK(WaitForTabletSplitCompletion(kNumInitialTablets + 1));

  client::TableHandle table2;
  auto table2_name = client::YBTableName(YQL_DATABASE_CQL, "my_keyspace", "ql_client_test_table_2");
  client::kv_table_test::CreateTable(
      client::Transactional(true), kNumInitialTablets, client_.get(), &table2, table2_name);
  ASSERT_OK(WriteRowsAndFlush(&table2, kNumRowsPerBatch));

  // The tablet should not split while the split for the first table is outstanding.
  SleepForBgTaskIters(2);
  ASSERT_NOK(WaitForTabletSplitCompletion(
      kNumInitialTablets + 1, // expected_non_split_tablets
      0,                      // expected_split_tablets (default)
      0,                      // num_replicas_online (default)
      table2_name,            // table
      false));                // core_dump_on_failure

  // After deleting the first table, its split should no longer be counted for an ongoing split, so
  // the second table's tablet should split.
  ASSERT_OK(client_->DeleteTable(client::kTableName));
  ASSERT_OK(WaitForTabletSplitCompletion(
      kNumInitialTablets + 1, // expected_non_split_tablets
      0,                      // expected_split_tablets (default)
      0,                      // num_replicas_online (default)
      table2_name));          // table
}

TEST_F(AutomaticTabletSplitITest, IncludeTasksInOutstandingSplits) {
  constexpr int kNumRowsPerBatch = 1000;
  constexpr int kInitialNumTablets = 2;

  // Only allow one tablet split to start.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_reject_delete_not_serving_tablet_rpc) = true;

  // Start with two tablets. Only one should be chosen for splitting, and it should stall (but be
  // counted as outstanding) until the pause is removed.
  SetNumTablets(kInitialNumTablets);
  CreateTable();
  ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch));

  // Assert that the other tablet does not get split.
  SleepForBgTaskIters(2);
  ASSERT_NOK(WaitForTabletSplitCompletion(
      kInitialNumTablets + 1,               // expected_non_split_tablets
      1,                                    // expected_split_tablets
      0,                                    // num_replicas_online (default)
      client::kTableName,                   // table (default)
      false));                              // core_dump_on_failure

  // Allow no new splits. The stalled split task should resume after the pause is removed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  auto& master = ASSERT_RESULT(GetLeaderMaster()).get();
  ASSERT_OK(master.tablet_split_manager().WaitUntilIdle());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_tserver_get_split_key) = false;
  ASSERT_OK(WaitForTabletSplitCompletion(kInitialNumTablets + 1, /* expected_non_split_tablets */
                                         1 /* expected_split_tablets */));
  SleepForBgTaskIters(2);
  ASSERT_NOK(WaitForTabletSplitCompletion(
      kInitialNumTablets + 2,               // expected_non_split_tablets
      1,                                    // expected_split_tablets
      0,                                    // num_replicas_online (default)
      client::kTableName,                   // table (default)
      false));                              // core_dump_on_failure
}

TEST_F(AutomaticTabletSplitITest, FailedSplitIsRestarted) {
  constexpr int kNumRowsPerBatch = 1000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  // Fail the split on the tserver.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 1;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch));

  // The split should fail because of the test flag.
  SleepForBgTaskIters(2);
  ASSERT_NOK(WaitForTabletSplitCompletion(
      2,                                    // expected_non_split_tablets
      0,                                    // expected_split_tablets (default)
      0,                                    // num_replicas_online (default)
      client::kTableName,                   // table (default)
      false));                              // core_dump_on_failure

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 0;
  ASSERT_OK(WaitForTabletSplitCompletion(2));
}

// The below test asserts that the split validation logic on master doesn't gate
// retry of split op in the following case -
// 1. master initiated split which then bumped the table from low phase to high phase splitting.
// 2. master encountered failure on the split rpc to the tserver for
//    FLAGS_unresponsive_ts_rpc_retry_limit times, and gave up on the rpc.
// 3. Child tablets are stuck in creating state, and are being accounted towards num_partitions.
TEST_F(AutomaticTabletSplitITest, PhasePromotionAccountsForSplitRetry) {
  constexpr int kNumRowsPerBatch = 1000;

  ASSERT_EQ(cluster_->num_tablet_servers(), 3);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_shard_count_per_node) = 8;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_high_phase_size_threshold_bytes) = 1_GB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_force_split_threshold_bytes) = 2_GB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
      std::numeric_limits<int32>::max();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(kNumRowsPerBatch));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  // Fail the split at the tserver, and bump the table to high phase splitting
  // at the master.
  StringWaiterLogSink log_waiter(
      "Failing tablet split due to FLAGS_TEST_fail_tablet_split_probability");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  ASSERT_OK(log_waiter.WaitFor(60s * kTimeMultiplier));
  LOG(INFO) << "Split RPC failed. Grandchildren registered but split not applied.";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 0;

  // Allow the split to proceed. The split manager should detect the CREATING grandchildren,
  // add the parent to splits_to_restart, and successfully restart the split. With the fix
  // (skipping ShouldSplitValidCandidate for tablets with registered children), this succeeds
  // despite the table now being in the high phase.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tablet_split_probability) = 0;

  ASSERT_OK(WaitForTabletSplitCompletion(
    /* expected_non_split_tablets */ 2,
    /* expected_split_tablets */ 0,
    /* num_replicas_online */ 0,
    /* table */ client::kTableName,
    /* core_dump_on_failure */ false));
}

TEST_F(AutomaticTabletSplitITest, TabletSplitCandidatesMetric) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  SetNumTablets(2);
  CreateTable();

  auto* master = cluster_->mini_master()->master();
  auto metric_entity = master->metric_entity_cluster();
  auto metric = metric_entity->FindOrNull<AtomicGauge<uint64_t>>(METRIC_tablet_split_candidates);
  ASSERT_NE(metric, nullptr);
  ASSERT_EQ(metric->value(), 0);

  // Insert data to make tablets eligible for splitting.
  constexpr int kNumRowsPerBatch = 1000;
  ASSERT_OK(WriteRows(kNumRowsPerBatch, 1));
  for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
    ASSERT_OK(FlushAllTabletReplicas(peer->tablet_id(), table_->id()));
  }

  // Wait for metric to be 1 (one tablet splitting, one still eligible).
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return metric->value() == 1;
  }, 30s * kTimeMultiplier, "Wait for metric == 1"));

  // Allow more splits to proceed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 10;

  // Wait for metric to hit 0 (all eligible tablets have split).
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return metric->value() == 0;
  }, 30s * kTimeMultiplier, "Wait for metric == 0"));
}

TEST_F(AutomaticTabletSplitITest, OutstandingTabletSplitsMetric) {
  constexpr int kTabletSplitLimit = 3;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = kTabletSplitLimit;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  SetNumTablets(kTabletSplitLimit);
  CreateTable();

  auto* master = cluster_->mini_master()->master();
  auto metric_entity = master->metric_entity_cluster();
  auto metric =
      metric_entity->FindOrNull<AtomicGauge<uint64_t>>(METRIC_outstanding_tablet_splits);
  ASSERT_NE(metric, nullptr);
  ASSERT_EQ(metric->value(), 0);

  constexpr int kNumRowsPerBatch = 1000;
  ASSERT_OK(WriteRows(kNumRowsPerBatch, 1));
  for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
    ASSERT_OK(FlushAllTabletReplicas(peer->tablet_id(), table_->id()));
  }

  // With compactions disabled, post-split children retain orphaned data and all kTabletSplitLimit
  // splits remain outstanding.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return metric->value() == kTabletSplitLimit;
  }, 30s * kTimeMultiplier, "Wait for outstanding splits metric == kTabletSplitLimit"));
}

// GH#12362: After post-split compaction, a remote bootstrap of the split child must not keep
// the parent counted as an outstanding compacting split. The new replica's
// may_have_orphaned_post_split_data defaults to true until it can report drive info.
TEST_F(AutomaticTabletSplitITest, RemoteBootstrapAfterPostSplitDoesNotHoldOutstandingSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  // High enough that automatic splitting will not schedule new splits of the children.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1LL << 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = 1;

  constexpr auto kNumRows = kDefaultNumRows;
  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto source_tablet_info = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  ASSERT_OK(catalog_mgr->TEST_SplitTablet(source_tablet_info, split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2));
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));

  auto metric =
      cluster_->mini_master()->master()->metric_entity_cluster()->FindOrNull<AtomicGauge<uint64_t>>(
          METRIC_outstanding_tablet_splits);
  ASSERT_NE(metric, nullptr);
  SleepForBgTaskIters(4);
  ASSERT_EQ(metric->value(), 0);

  auto child_peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  ASSERT_FALSE(child_peers.empty());
  const auto child_id = child_peers[0]->tablet_id();
  const auto child_info = ASSERT_RESULT(catalog_mgr->GetTabletInfo(child_id));

  size_t leader_idx = 0;
  CHECK_NOTNULL(GetLeaderForTablet(cluster_.get(), child_id, &leader_idx));
  const auto leader_id = cluster_->mini_tablet_server(leader_idx)->server()->permanent_uuid();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = true;
  const auto new_ts = cluster_->num_tablet_servers();
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(new_ts + 1));
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  const auto new_ts_id = cluster_->mini_tablet_server(new_ts)->server()->permanent_uuid();

  ASSERT_OK(itest::AddServer(
      ts_map[leader_id].get(), child_id, ts_map[new_ts_id].get(),
      consensus::PeerMemberType::PRE_VOTER, std::nullopt, kRpcTimeout));
  ASSERT_OK(itest::WaitForTabletConfigChange(child_info, new_ts_id, consensus::ADD_SERVER));
  ASSERT_OK(itest::WaitUntilTabletInState(child_info, new_ts_id, tablet::NOT_STARTED));
  // GH#33874: The heartbeat from the RBSing tserver sets the member type to UNKNOWN_MEMBER_TYPE.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (const auto& [ts_uuid, replica] : *child_info->GetReplicaLocations()) {
      if (ts_uuid == new_ts_id &&
          replica.member_type == consensus::PeerMemberType::UNKNOWN_MEMBER_TYPE) {
        return true;
      }
    }
    return false;
  }, 20s * kTimeMultiplier, "Waiting for RBSing peer to report UNKNOWN_MEMBER_TYPE."));

  SleepForBgTaskIters(4);
  ASSERT_EQ(metric->value(), 0)
      << "PRE_VOTER remote bootstrap after post-split compaction should not hold an outstanding "
         "split slot";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = false;
}

TEST_F(AutomaticTabletSplitITest, TrackedTabletListDropsSmallTablets) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(1000));

  // A heartbeat with a replica above the threshold puts the tablet on the list.
  auto& split_manager = ASSERT_RESULT(GetLeaderMaster()).get().tablet_split_manager();
  ASSERT_OK(WaitFor([&] {
    return split_manager.TEST_NumTrackedTablets() > 0;
  }, 30s * kTimeMultiplier, "Wait for a tracked tablet"));

  // No tablet is above the new threshold, so the split manager drops them all.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1LL << 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  ASSERT_OK(WaitFor([&] {
    return split_manager.TEST_NumTrackedTablets() == 0;
  }, 30s * kTimeMultiplier, "Wait for no tracked tablets"));
}

TEST_F(AutomaticTabletSplitITest, SplitAfterThresholdLowered) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(1000));

  auto& split_manager = ASSERT_RESULT(GetLeaderMaster()).get().tablet_split_manager();
  ASSERT_OK(WaitFor([&] {
    return split_manager.TEST_NumTrackedTablets() > 0;
  }, 30s * kTimeMultiplier, "Wait for a tracked tablet"));

  // The tablet is below the threshold, so the split manager drops it from the list.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1LL << 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  ASSERT_OK(WaitFor([&] {
    return split_manager.TEST_NumTrackedTablets() == 0;
  }, 30s * kTimeMultiplier, "Wait for no tracked tablets"));

  // The tservers do not report the unchanged size again. The lower threshold alone must make
  // the split manager look at the tablet.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1;
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2));
}

// Similar to the FailedSplitIsRestarted test, but crash instead.
TEST_F(AutomaticTabletSplitExternalMiniClusterITest, CrashedSplitIsRestarted) {
  constexpr int kNumRows = 1000;

  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_shard_count_per_node", "1"));
  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_size_threshold_bytes", "0"));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_fault_crash_after_registering_split_children", "1.0"));
  ASSERT_OK(cluster_->SetFlagOnTServers("rocksdb_disable_compactions", "true"));

  CreateSingleTablet();
  const TabletId tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  ExternalMaster* master_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(WriteRows(kNumRows, 1));

  // Sleep to wait for the transaction to be applied from intents.
  std::this_thread::sleep_for(2s);
  // Flush to ensure SST files are generated so splitting can occur.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->FlushTabletsOnSingleTServer(i, {tablet_id}));
  }

  const auto kCrashTime = 10s;
  const auto sleep_time = (FLAGS_catalog_manager_bg_task_wait_ms +
                     FLAGS_tserver_heartbeat_metrics_interval_ms) * 2ms + kCrashTime;
  ASSERT_OK(WaitFor([&]() {
    return !master_leader->IsProcessAlive();
  }, sleep_time * kTimeMultiplier, "Waiting for master leader to crash after trying to split."));

  ASSERT_OK(master_leader->Restart());
  ASSERT_OK(WaitFor([&]() {
    return master_leader->IsProcessAlive();
  }, 30s * kTimeMultiplier, "Waiting for master leader to restart."));

  // These flags get cleared when we restart, so we need to set them again.
  ASSERT_OK(cluster_->SetFlag(master_leader, "tablet_split_low_phase_shard_count_per_node", "1"));
  ASSERT_OK(cluster_->SetFlag(master_leader, "tablet_split_low_phase_size_threshold_bytes", "0"));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto tablets = CHECK_RESULT(cluster_->ListTablets(cluster_->tablet_server(0)));
    int running_tablets = 0;
    for (const auto& tablet : tablets.status_and_schema()) {
      const auto& status = tablet.tablet_status();
      if (status.state() == tablet::RaftGroupStatePB::RUNNING &&
          status.table_id() == table_->id() &&
          status.tablet_data_state() == tablet::TABLET_DATA_READY) {
        ++running_tablets;
      }
    }
    return running_tablets == 2;
  }, split_completion_timeout_sec_, "Waiting for split children to be running."));
}

class  AutomaticTabletSplitAddServerITest: public AutomaticTabletSplitITest {
 public:
  void SetUp() override {
    AutomaticTabletSplitITest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 0;
    // Skip post split compaction to protect child tablets from being split.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  }

  void BuildTServerMap() {
    ts_map_ = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  }

  void AddTabletToNewTServer(const TabletId& tablet_id,
                         const std::string& leader_id,
                         consensus::PeerMemberType peer_type) {
    const auto new_ts = cluster_->num_tablet_servers();
    ASSERT_OK(cluster_->AddTabletServer());
    ASSERT_OK(cluster_->WaitForTabletServerCount(new_ts + 1));
    const auto new_tserver = cluster_->mini_tablet_server(new_ts)->server();
    const auto new_ts_id = new_tserver->permanent_uuid();
    LOG(INFO) << "Added new tserver: " << new_ts_id;

    auto* const catalog_mgr = ASSERT_RESULT(catalog_manager());
    const auto tablet = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
    BuildTServerMap();
    const auto leader = ts_map_[leader_id].get();

    // Replicate to the new tserver.
    ASSERT_OK(itest::AddServer(
        leader, tablet_id, ts_map_[new_ts_id].get(), peer_type, std::nullopt, kRpcTimeout));

    // Wait for config change reported to master.
    ASSERT_OK(itest::WaitForTabletConfigChange(tablet, new_ts_id, consensus::ADD_SERVER));

    // Wait until replicated to new tserver.
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return itest::GetNumTabletsOfTableOnTS(new_tserver, table_->id()) == 1;
    }, 20s * kTimeMultiplier, "Waiting for new tserver having one tablet."));
  }

  Result<size_t> GetLeaderIdx(const master::TabletInfoPtr tablet) {
    const auto leader_ts_desc = CHECK_RESULT(tablet->GetLeader());
    for (size_t idx = 0; idx < cluster_->num_tablet_servers(); ++idx) {
      const auto tserver = cluster_->mini_tablet_server(idx)->server();
      if (tserver->permanent_uuid() == leader_ts_desc->permanent_uuid()) {
        return idx;
      }
    }
    return STATUS(NotFound, Format("No tserver hosts leader of tablet $0", tablet->id()));
  }

  itest::TabletServerMap ts_map_;
};

TEST_F(AutomaticTabletSplitAddServerITest, DoNotSplitTabletDoingRBS) {
  // A tablet that already has RF running voters must not be split while a fourth replica is being
  // remote bootstrapped as PRE_VOTER. While the copy is in progress the destination reports the
  // peer without a consensus state, so the master records it with member type UNKNOWN_MEMBER_TYPE
  // rather than PRE_VOTER, and the check must not depend on seeing PRE_VOTER. No voter is removed
  // before the RBS starts: an earlier version of this test did that, so its refusal came from the
  // under-replication branch and the bootstrapping replica was never what blocked the split.

  CreateSingleTablet();
  ASSERT_OK(WriteRows());

  BuildTServerMap();

  const auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto tablet = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto tablet_id = tablet->id();
  const auto leader_idx = ASSERT_RESULT(GetLeaderIdx(tablet));
  const auto leader_ts = cluster_->mini_tablet_server(leader_idx)->server();
  const auto leader_id = leader_ts->permanent_uuid();
  const auto follower_idx = (leader_idx + 1) % 3;
  const auto follower_id = cluster_->mini_tablet_server(follower_idx)->server()->permanent_uuid();
  LOG(INFO) << "Source tablet id " << tablet_id;

  // Start RBS of a fourth replica but pause it before downloading the WAL.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = true;
  AddTabletToNewTServer(tablet_id, leader_id, consensus::PeerMemberType::PRE_VOTER);

  const auto new_ts_idx = cluster_->num_tablet_servers() - 1;
  const auto new_ts_id = cluster_->mini_tablet_server(new_ts_idx)->server()->permanent_uuid();

  // Wait for the destination's own heartbeat. From here on the replica is NOT_STARTED in the
  // master's map and its member type is whatever the consensus-less report left there.
  ASSERT_OK(itest::WaitUntilTabletInState(tablet, new_ts_id, tablet::NOT_STARTED));
  {
    const auto replicas = tablet->GetReplicaLocations();
    const auto it = replicas->find(new_ts_id);
    ASSERT_NE(it, replicas->end());
    LOG(INFO) << "Bootstrapping replica as seen by the master: " << it->second.ToString();
    ASSERT_NE(it->second.member_type, consensus::PeerMemberType::VOTER);
  }

  // The config change rebuilt the replica map, which leaves the original replicas in state UNKNOWN
  // until each reports again. Wait for them, so that the refusal below can only be due to the
  // bootstrapping replica and not to a voter that is momentarily "not running".
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (const auto& [ts_uuid, replica] : *tablet->GetReplicaLocations()) {
      if (ts_uuid != new_ts_id &&
          (replica.member_type != consensus::PeerMemberType::VOTER ||
           replica.state != tablet::RaftGroupStatePB::RUNNING)) {
        return false;
      }
    }
    return true;
  }, 20s * kTimeMultiplier, "Waiting for the original replicas to report RUNNING."));

  // The check must refuse the split even though the tablet has exactly RF running voters. This is
  // the regression assertion: the previous check only rejected PRE_VOTER and counted VOTERs, so it
  // returned OK here.
  {
    const auto status = master::CheckLiveReplicasForSplit(
        tablet_id, *tablet->GetReplicaLocations(), FLAGS_replication_factor);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "is not running or is being bootstrapped");
  }

  // Let the split manager run a few times; nothing must be split while the RBS is paused.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));
  ASSERT_EQ(itest::GetNumTabletsOfTableOnTS(leader_ts, table_->id()), 1);

  // Let the RBS finish. The new peer is promoted to VOTER, which makes the tablet over-replicated,
  // so still no split. The promotion is another config change that rebuilds the replica map, so
  // wait until all four replicas are running voters again, not just the new one; otherwise the
  // check may refuse for "not running" rather than for over-replication.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = false;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    const auto replicas = tablet->GetReplicaLocations();
    if (replicas->size() != 4) {
      return false;
    }
    for (const auto& [ts_uuid, replica] : *replicas) {
      if (replica.member_type != consensus::PeerMemberType::VOTER ||
          replica.state != tablet::RaftGroupStatePB::RUNNING) {
        return false;
      }
    }
    return true;
  }, 60s * kTimeMultiplier, "Waiting for all four replicas to be running voters."));
  {
    const auto status = master::CheckLiveReplicasForSplit(
        tablet_id, *tablet->GetReplicaLocations(), FLAGS_replication_factor);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "over replicated");
  }
  ASSERT_EQ(itest::GetNumTabletsOfTableOnTS(leader_ts, table_->id()), 1);

  // Remove one of the original followers to get back to RF voters; the split must now go through.
  ASSERT_OK(itest::RemoveServer(
      ts_map_[leader_id].get(), tablet_id, ts_map_[follower_id].get(), std::nullopt, kRpcTimeout));
  ASSERT_OK(itest::WaitForTabletConfigChange(tablet, follower_id, consensus::REMOVE_SERVER));
  ASSERT_OK(WaitForTabletSplitCompletion(2));
}

TEST_F(AutomaticTabletSplitAddServerITest, DoNotSplitOverReplicatedTablet) {
  // Test should not schedule automatic tablet split on over-replicated tablet.

  CreateSingleTablet();
  ASSERT_OK(WriteRows());

  auto* const catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto tablet = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto tablet_id = tablet->id();
  const auto leader_idx = ASSERT_RESULT(GetLeaderIdx(tablet));
  const auto leader_ts = cluster_->mini_tablet_server(leader_idx)->server();
  const auto leader_id = leader_ts->permanent_uuid();
  const auto follower_idx = (leader_idx + 1) % 3;
  const auto follower_id = cluster_->mini_tablet_server(follower_idx)->server()->permanent_uuid();
  LOG(INFO) << "Source tablet id " << tablet_id;

  // Create a new tserver and add tablet to it. By adding it as PRE_VOTER, it will be promoted
  // to be VOTER and will participate in raft consensus.
  AddTabletToNewTServer(tablet_id, leader_id, consensus::PeerMemberType::PRE_VOTER);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  // Should fail to split because of over replication.
  ASSERT_NOK(master::CheckLiveReplicasForSplit(
      tablet_id, *tablet->GetReplicaLocations(), FLAGS_replication_factor));
  ASSERT_EQ(itest::GetNumTabletsOfTableOnTS(leader_ts, table_->id()), 1);

  // Remove tablet from follower to let tablet live replicas == table replication factor.
  ASSERT_OK(itest::RemoveServer(
      ts_map_[leader_id].get(), tablet_id, ts_map_[follower_id].get(), std::nullopt, kRpcTimeout));
  ASSERT_OK(itest::WaitForTabletConfigChange(tablet, follower_id, consensus::REMOVE_SERVER));

  // Should succeed to split since live replicas = 3 after RemoveServer.
  ASSERT_OK(WaitForTabletSplitCompletion(2));
}

TEST_F(AutomaticTabletSplitAddServerITest, SplitTabletWithReadReplica) {
  // Test split on tablet with 3 live replicas and one read replica,
  // it should not be treated as over-replicated and succeed.

  CreateSingleTablet();
  ASSERT_OK(WriteRows());

  const auto catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto tablet = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto tablet_id = tablet->id();
  const auto leader_idx = ASSERT_RESULT(GetLeaderIdx(tablet));
  const auto leader_ts = cluster_->mini_tablet_server(leader_idx)->server();
  const auto leader_id = leader_ts->permanent_uuid();
  LOG(INFO) << "Source tablet id " << tablet_id;

  // Create a new tserver and add tablet to it By adding it as PRE_OBSERVER,
  // it will be promoted to be OBSERVER after RBS is done and will be a read replica.
  AddTabletToNewTServer(tablet_id, leader_id, consensus::PeerMemberType::PRE_OBSERVER);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  // Should succeed to split because read replica should not cause over replication.
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2,
                                         /* expected_split_tablets = */ 0,
                                         /* num_replicas_online = */ 4));
}

TEST_F(AutomaticTabletSplitAddServerITest, ReadReplicaTServerDoesNotLowerSplitPhase) {
  // A read-replica tserver in the live placement's zone hosts no leaders, so it must not count
  // toward the tablets-per-tserver ratio: 3 tablets on 3 primary tservers is past the low phase.
  // MiniCluster gives every tserver its own region, so the live placement needs a block per
  // primary tserver, and the read-replica tserver shares tserver 0's zone so that the zone filter
  // alone would count it.
  const auto& ts0_opts = *cluster_->mini_tablet_server(0)->options();
  const std::string kReadReplicaPlacementUuid = "read_replica";
  master::MasterClusterClient cluster_client(
      ASSERT_RESULT(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>()));
  auto config = ASSERT_RESULT(cluster_client.GetMasterClusterConfig());
  auto* live_replicas = config.mutable_replication_info()->mutable_live_replicas();
  live_replicas->set_num_replicas(3);
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    auto* live_block = live_replicas->add_placement_blocks();
    *live_block->mutable_cloud_info() =
        cluster_->mini_tablet_server(i)->options()->MakeCloudInfoPB();
    live_block->set_min_num_replicas(1);
  }
  auto* read_replicas = config.mutable_replication_info()->add_read_replicas();
  read_replicas->set_placement_uuid(kReadReplicaPlacementUuid);
  read_replicas->set_num_replicas(1);
  auto* read_replica_block = read_replicas->add_placement_blocks();
  *read_replica_block->mutable_cloud_info() = ts0_opts.MakeCloudInfoPB();
  read_replica_block->set_min_num_replicas(1);
  ASSERT_OK(cluster_client.ChangeMasterClusterConfig(std::move(config)));

  SetNumTablets(3);
  CreateTable();
  auto* const catalog_mgr = ASSERT_RESULT(catalog_manager());
  const auto table_info = ASSERT_NOTNULL(catalog_mgr->GetTableInfo(table_->id()));
  ASSERT_EQ(ASSERT_RESULT(catalog_mgr->GetTableSplitPhase(table_info)), master::SplitPhase::kHigh);

  auto opts = ASSERT_RESULT(tserver::TabletServerOptions::CreateTabletServerOptions());
  opts.SetPlacement(
      ts0_opts.placement_cloud(), ts0_opts.placement_region(), ts0_opts.placement_zone());
  opts.placement_uuid = kReadReplicaPlacementUuid;
  ASSERT_OK(cluster_->AddTabletServer(opts));
  ASSERT_OK(cluster_->WaitForTabletServerCount(4));
  ASSERT_EQ(ASSERT_RESULT(catalog_mgr->GetTableSplitPhase(table_info)), master::SplitPhase::kHigh);

  // The fixture sets the low phase threshold to 0, so any flushed tablet would split in the low
  // phase; in the high phase none reaches tablet_split_high_phase_size_threshold_bytes.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  ASSERT_OK(WriteRowsAndFlush());
  SleepForBgTaskIters(4);
  ASSERT_EQ(table_info->TabletCount(), 3);
}

// Regression test for the race between ApplyTabletSplit and TSTabletManager::StartShutdown.
TEST_F_EX(
    TabletSplitITest, YB_DISABLE_TEST_IN_TSAN(SplitApplyAfterTabletManagerStartShutdownBegins),
    TabletSplitExternalMiniClusterITest) {
  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush());

  const auto tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto* leader_ts = cluster_->tablet_server(leader_idx);

  LogWaiter updates_paused_waiter(
    leader_ts, "Pausing due to flag TEST_pause_update_majority_replicated");
  ASSERT_OK(cluster_->SetFlag(leader_ts, "TEST_pause_update_majority_replicated", "true"));
  ASSERT_OK(SplitTablet(tablet_id));
  // Wait for the split op to reach the pause point in UpdateMajorityReplicated.
  ASSERT_OK(updates_paused_waiter.WaitFor(3s * kTimeMultiplier));

  ASSERT_OK(cluster_->SetFlag(
      leader_ts, "TEST_pause_after_ts_manager_started_quiescing", "true"));
  LogWaiter shutdown_paused_waiter(
      leader_ts, "Pausing due to flag TEST_pause_after_ts_manager_started_quiescing");

  ASSERT_OK(leader_ts->Kill(SIGTERM));
  ASSERT_OK(shutdown_paused_waiter.WaitFor(3s * kTimeMultiplier));

  // Resume the apply path and ensure that the tserver doesn't crash.
  ASSERT_OK(cluster_->SetFlag(leader_ts, "TEST_pause_update_majority_replicated", "false"));

  ASSERT_NOK(cluster_->WaitForTSToCrash(leader_ts, MonoDelta::FromSeconds(5) * kTimeMultiplier));
  ASSERT_OK(cluster_->SetFlag(
    leader_ts, "TEST_pause_after_ts_manager_started_quiescing", "false"));
  leader_ts->Shutdown();
  ASSERT_OK(leader_ts->Restart());
  ASSERT_OK(cluster_->WaitForTabletsRunning(leader_ts, 10s * kTimeMultiplier));

  ASSERT_OK(WaitForTabletsExcept(/* num_tablets */ 2, leader_idx, tablet_id));
}

class TabletSplitSingleServerITest : public TabletSplitITest {
 protected:
  int64_t GetRF() override { return 1; }

  Result<tablet::TabletPeerPtr> GetSingleTabletLeaderPeer() {
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
    SCHECK_EQ(peers.size(), 1U, IllegalState, "Expected only a single tablet leader.");
    return peers.at(0);
  }

  Status AlterTableSetDefaultTTL(int ttl_sec) {
    const auto table_name = table_.name();
    auto alterer = client_->NewTableAlterer(table_name);
    alterer->wait(true);
    TableProperties table_properties;
    table_properties.SetDefaultTimeToLive(ttl_sec * MonoTime::kMillisecondsPerSecond);
    alterer->SetTableProperties(table_properties);
    return alterer->Alter();
  }

  Status TestSplitBeforeParentDeletion(bool hide_only);

  void TestRetryableWrite();
  void TestRetryableWriteAfterSplitChildRestart(bool flush_child_bootstrap_state);
};

// Parameterized extension to test N-way tablet split.
// Block settings: small data blocks give Cross enough cut points for N-way splits; small index
// blocks + min_keys_per_index_block=10 give a production-like 2+ level index.
class TabletNSplitSingleServerITest :
    public TabletSplitSingleServerITest,
    public testing::WithParamInterface<int> {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_min_keys_per_index_block) = 10;
    TabletSplitSingleServerITest::SetUp();
    cluster_->SetSplitFactor(GetParam());
  }

  size_t DbBlockSizeBytes() const override { return 256; }
  size_t DbIndexBlockSizeBytes() const override { return 1_KB; }

  // Verifies the index is 2+ levels, so the test really covers multi-level index traversal.
  static void AssertMultiLevelIndex(tablet::Tablet* tablet) {
    auto table_reader = dynamic_cast<rocksdb::BlockBasedTable*>(
        ASSERT_RESULT(tablet->regular_db()->TEST_GetLargestSstTableReader()));
    ASSERT_NE(table_reader, nullptr);
    auto index_reader_base = ASSERT_RESULT(table_reader->TEST_GetIndexReader());
    auto index_reader = dynamic_cast<rocksdb::MultiLevelIndexReader*>(index_reader_base.get());
    ASSERT_NE(index_reader, nullptr);
    ASSERT_GE(index_reader->TEST_GetNumLevels(), 2U);
  }
};

// Start tablet split, create Index to start backfill while split operation in progress
// and check backfill state.
TEST_F(TabletSplitSingleServerITest, TestBackfillDuringSplit) {
  // TODO(#11695) -- Switch this back to a TabletServerITest
  constexpr auto kNumRows = 10000UL;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_apply_tablet_split_inject_delay_ms) = 200 * kTimeMultiplier;

  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto table = catalog_mgr->GetTableInfo(table_->id());
  auto source_tablet_info = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto source_tablet_id = source_tablet_info->id();

  // Send SplitTablet RPC to the tablet leader.
  ASSERT_OK(catalog_mgr->TEST_SplitTablet(source_tablet_info, split_hash_code));

  int indexed_column_index = 1;
  const client::YBTableName index_name(
        YQL_DATABASE_CQL, table_.name().namespace_name(),
        table_.name().table_name() + '_' +
          table_.schema().Column(indexed_column_index).name() + "_idx");
  // Create index while split operation in progress
  PrepareIndex(client::Transactional(GetIsolationLevel() != IsolationLevel::NON_TRANSACTIONAL),
               index_name, indexed_column_index);

  // Check that source table is not backfilling and wait for tablet split completion
  ASSERT_FALSE(table->IsBackfilling());
  ASSERT_OK(WaitForTabletSplitCompletion(2));
  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows));

  ASSERT_OK(index_.Open(index_name, client_.get()));
  ASSERT_OK(WaitFor([&] {
    auto rows_count = CountRows(NewSession(), index_);
    if (!rows_count.ok()) {
      return false;
    }
    return *rows_count == kNumRows;
  }, 30s * kTimeMultiplier, "Waiting for backfill index"));
}

// Create Index to start backfill, check split is not working while backfill in progress
// and check backfill state.
TEST_F(TabletSplitSingleServerITest, TestSplitDuringBackfill) {
  // TODO(#11695) -- Switch this back to a TabletServerITest
  constexpr auto kNumRows = 10000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_slowdown_backfill_alter_table_rpcs_ms) = 200 * kTimeMultiplier;

  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));

  int indexed_column_index = 1;
  const client::YBTableName index_name(
        YQL_DATABASE_CQL, table_.name().namespace_name(),
        table_.name().table_name() + '_' +
          table_.schema().Column(indexed_column_index).name() + "_idx");
  // Create index and start backfill
  PrepareIndex(client::Transactional(GetIsolationLevel() != IsolationLevel::NON_TRANSACTIONAL),
               index_name, indexed_column_index);

  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto table = catalog_mgr->GetTableInfo(table_->id());
  auto source_tablet_info = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));
  const auto source_tablet_id = source_tablet_info->id();

  // Check that source table is backfilling
  ASSERT_OK(WaitFor([&] {
    return table->IsBackfilling();
  }, 30s * kTimeMultiplier, "Waiting for start backfill index"));

  // Send SplitTablet RPC to the tablet leader while backfill in progress
  ASSERT_NOK(catalog_mgr->TEST_SplitTablet(source_tablet_info, split_hash_code));

  ASSERT_OK(WaitFor([&] {
    return !table->IsBackfilling();
  }, 30s * kTimeMultiplier, "Waiting for backfill index"));
  ASSERT_OK(catalog_mgr->TEST_SplitTablet(source_tablet_info, split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(2));
  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows));
}

TEST_P(TabletNSplitSingleServerITest, ComputeSplitKeys) {
  constexpr auto kNumRows = kDefaultNumRows;
  // Setup table with rows.
  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(kNumRows));

  // Compute split keys.
  auto tablet_peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  auto tablet = ASSERT_RESULT(tablet_peer->shared_tablet());
  ASSERT_NO_FATALS(AssertMultiLevelIndex(tablet.get()));

  const auto split_factor = cluster_->GetSplitFactor();
  const auto expected_num_keys = split_factor - 1;
  const auto split_keys = ASSERT_RESULT(tablet->GetSplitKeys(split_factor));
  const auto& encoded_keys = split_keys.encoded_keys;
  const auto& partition_keys = split_keys.partition_keys;

  EXPECT_EQ(encoded_keys.size(), expected_num_keys);
  EXPECT_EQ(partition_keys.size(), expected_num_keys);

  // Verify split keys form valid exclusive child partitions.
  for (auto i = 1; i < expected_num_keys; ++i) {
    EXPECT_LT(encoded_keys[i - 1], encoded_keys[i]);
    EXPECT_LT(partition_keys[i - 1], partition_keys[i]);
  }
}

TEST_P(TabletNSplitSingleServerITest, GetSplitKeys) {
  constexpr auto kNumRows = kDefaultNumRows;
  // Setup table with rows.
  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndGetMiddleHashCode(kNumRows));
  const auto source_tablet_id =
      ASSERT_RESULT(GetSingleTestTabletInfo(ASSERT_RESULT(catalog_manager())))->id();

  // Flush tablet and directly compute expected split keys.
  auto tablet_peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  auto tablet = ASSERT_RESULT(tablet_peer->shared_tablet());
  ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  ASSERT_NO_FATALS(AssertMultiLevelIndex(tablet.get()));
  const auto split_keys = ASSERT_RESULT(tablet->GetSplitKeys(cluster_->GetSplitFactor()));
  const auto& expected_split_encoded_keys = split_keys.encoded_keys;
  const auto expected_first_split_key_hash =
      CHECK_RESULT(dockv::DocKey::DecodeHash(expected_split_encoded_keys.front()));

  // Send RPC.
  auto resp = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));

  // Validate response.
  CHECK(!resp.has_error()) << resp.error().DebugString();

  // Validate the singular split key fields in the response.
  auto decoded_split_key_hash =
      CHECK_RESULT(dockv::DocKey::DecodeHash(resp.deprecated_split_encoded_key()));
  EXPECT_EQ(decoded_split_key_hash, expected_first_split_key_hash);
  auto decoded_partition_key_hash = dockv::PartitionSchema::DecodeMultiColumnHashValue(
      resp.deprecated_split_partition_key());
  EXPECT_EQ(decoded_partition_key_hash, expected_first_split_key_hash);

  // Validate the repeated N-way split key fields in the response.
  EXPECT_EQ(expected_split_encoded_keys.size(), resp.split_encoded_keys_size());
  EXPECT_EQ(expected_split_encoded_keys.size(), resp.split_partition_keys_size());
  for (size_t i = 0; i < expected_split_encoded_keys.size(); ++i) {
    const auto expected_split_key_hash =
        CHECK_RESULT(dockv::DocKey::DecodeHash(expected_split_encoded_keys[i]));
    const auto decoded_split_key_hash =
        CHECK_RESULT(dockv::DocKey::DecodeHash(resp.split_encoded_keys(narrow_cast<int>(i))));
    EXPECT_EQ(decoded_split_key_hash, expected_split_key_hash);
    auto decoded_partition_key_hash = dockv::PartitionSchema::DecodeMultiColumnHashValue(
        resp.split_partition_keys(narrow_cast<int>(i)));
    EXPECT_EQ(decoded_partition_key_hash, expected_split_key_hash);
  }
}

TEST_F(TabletSplitSingleServerITest, SplitKeyNotSupportedForTTLTablets) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_file_size_for_compaction) = 100_KB;

  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();
  ASSERT_RESULT(WriteRowsAndFlush(kNumRows));

  const auto source_tablet_id =
      ASSERT_RESULT(GetSingleTestTabletInfo(ASSERT_RESULT(catalog_manager())))->id();

  // Flush tablet and directly compute expected middle key.
  auto tablet_peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  auto tablet = tablet_peer->shared_tablet_maybe_null();
  ASSERT_OK(ASSERT_RESULT(tablet_peer->shared_tablet())
                ->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  ASSERT_OK(tablet->ForceManualRocksDBCompact());

  auto resp = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));
  ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();

  // Alter the table with a table TTL, and call GetSplitKey RPC, expecting a
  // "not supported" response.
  // Amount of time for the TTL is irrelevant, so long as it's larger than 0.
  ASSERT_OK(AlterTableSetDefaultTTL(/* ttl_sec = */ 1));

  resp = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));

  // Validate response.
  EXPECT_TRUE(resp.has_error());
  EXPECT_EQ(resp.error().code(),
      tserver::TabletServerErrorPB_Code::TabletServerErrorPB_Code_TABLET_SPLIT_DISABLED_TTL_EXPIRY);
  EXPECT_TRUE(resp.error().has_status());
  EXPECT_TRUE(resp.error().status().has_message());
  EXPECT_EQ(resp.error().status().code(),
            yb::AppStatusPB::ErrorCode::AppStatusPB_ErrorCode_NOT_SUPPORTED);

  // Reset table default TTL, GetSplitKey RPC should provide a middle key
  // since default TTL is reset now.
  ASSERT_OK(AlterTableSetDefaultTTL(/* ttl_sec = */ 0));

  // Validate response.
  resp = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));
  ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
}

TEST_F(TabletSplitSingleServerITest, MaxFileSizeTTLTabletOnlyValidForManualSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_file_size_for_compaction) = 100_KB;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;

  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();
  ASSERT_RESULT(WriteRowsAndFlush(kNumRows));

  auto& master = ASSERT_RESULT(GetLeaderMaster()).get();
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto* split_manager = &master.tablet_split_manager();
  auto source_tablet_info = ASSERT_RESULT(GetSingleTestTabletInfo(catalog_mgr));

  // Requires a metrics heartbeat to get max_file_size_for_compaction flag to master.
  auto ts_desc = ASSERT_RESULT(source_tablet_info->GetLeader());
  EXPECT_OK(WaitFor([&ts_desc]() -> Result<bool> {
      return ts_desc->uptime_seconds() > 0 && ts_desc->get_disable_tablet_split_if_default_ttl();
  }, 10s * kTimeMultiplier, "Wait for TServer to report metrics."));

  // Candidate tablet should still be valid since default TTL not enabled.
  ASSERT_OK(split_manager->ValidateSplitCandidateTablet(
      *source_tablet_info, /* parent = */ nullptr));

  // Alter the table with a table TTL, at which point tablet should no longer be valid
  // for tablet splitting.
  // Amount of time for the TTL is irrelevant, so long as it's larger than 0.
  ASSERT_OK(AlterTableSetDefaultTTL(/* ttl_sec = */ 1));
  ASSERT_NOK(split_manager->ValidateSplitCandidateTablet(
      *source_tablet_info, /* parent = */ nullptr));

  // Tablet should still be a valid candidate if ignore_ttl_validation is set to true
  // (e.g. for manual tablet splitting).
  ASSERT_OK(split_manager->ValidateSplitCandidateTablet(
      *source_tablet_info,
      /* parent = */ nullptr,
      master::IgnoreTtlValidation::kTrue,
      master::IgnoreDisabledList::kTrue));

  // A tablet should be a valid candidate if default TTL is set to 0 explicitly,
  // which is the only case to unset previously set TTL.
  ASSERT_OK(AlterTableSetDefaultTTL(/* ttl_sec = */ 0));
  ASSERT_OK(split_manager->ValidateSplitCandidateTablet(
      *source_tablet_info, /* parent = */ nullptr));
}

TEST_F(TabletSplitSingleServerITest, AutoSplitNotValidOnceCheckedForTtl) {
  const auto kSecondsBetweenChecks = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_prevent_split_for_ttl_tables_for_seconds)
      = kSecondsBetweenChecks;

  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();
  ASSERT_RESULT(WriteRowsAndFlush(kNumRows));

  auto& master = ASSERT_RESULT(GetLeaderMaster()).get();
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  auto* split_manager = &master.tablet_split_manager();
  auto table_info = ASSERT_NOTNULL(catalog_mgr->GetTableInfo(table_->id()));

  // Candidate table should start as a valid split candidate.
  ASSERT_OK(split_manager->ValidateSplitCandidateTable(table_info));

  // State that table should not be split for the next 1 second.
  // Candidate table should no longer be valid.
  split_manager->DisableSplittingForTtlTable(table_->id());
  ASSERT_NOK(split_manager->ValidateSplitCandidateTable(table_info));

  // After 2 seconds, table is a valid split candidate again.
  SleepFor(kSecondsBetweenChecks * 2s);
  ASSERT_OK(split_manager->ValidateSplitCandidateTable(table_info));

  // State again that table should not be split for the next 1 second.
  // Candidate table should still be a valid candidate if ignore_disabled_list
  // is true (e.g. in the case of manual tablet splitting).
  split_manager->DisableSplittingForTtlTable(table_->id());
  ASSERT_OK(split_manager->ValidateSplitCandidateTable(table_info,
      master::IgnoreDisabledList::kTrue));
}

TEST_F(TabletSplitSingleServerITest, ScheduledFullCompactionsDoNotBlockSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  const HybridTime now = clock_->Now();
  constexpr auto kNumRows = kDefaultNumRows;
  auto tserver = cluster_->mini_tablet_server(0)->server();
  auto compact_manager = tserver->tablet_manager()->full_compaction_manager();
  // Set compaction frequency to > 0.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_scheduled_full_compaction_frequency_hours) = 24;
  // Hold up full compaction before split.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;

  // Schedule full compaction on a single tablet.
  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  compact_manager->ScheduleFullCompactions();
  ASSERT_EQ(compact_manager->num_scheduled_last_execution(), 1);

  ASSERT_OK(SplitTabletAndValidate(split_hash_code, kNumRows));

  // Split and post-split compactions have finished.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));

  // Check that the metadata for all tablets got updated.
  for (auto peer : ASSERT_RESULT(ListTestTableActiveTabletPeers())) {
    EXPECT_GE(
        HybridTime(ASSERT_RESULT(peer->shared_tablet())->metadata()->last_full_compaction_time()),
        now);
  }
}

TEST_F(TabletSplitSingleServerITest, PostSplitCompactionsBlockScheduledFullCompactions) {
  constexpr auto kNumRows = kDefaultNumRows;
  auto tserver = cluster_->mini_tablet_server(0)->server();
  auto compact_manager = tserver->tablet_manager()->full_compaction_manager();
  // Set compaction frequency to > 0.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_scheduled_full_compaction_frequency_hours) = 24;

  // Hold up post-split compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = true;
  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));

  // Attempt to schedule full compactions, but don't expect any to be scheduled.
  compact_manager->ScheduleFullCompactions();
  ASSERT_EQ(compact_manager->num_scheduled_last_execution(), 0);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_full_compaction) = false;
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));

  // Try to schedule full compactions again, but shouldn't actually schedule any because
  // the post-split compactions finished too recently.
  compact_manager->ScheduleFullCompactions();
  ASSERT_EQ(compact_manager->num_scheduled_last_execution(), 0);

  // Change the compaction frequency to seconds, and try to schedule compactions again.
  const auto short_frequency = MonoDelta::FromSeconds(1);
  SleepFor(short_frequency);
  compact_manager->TEST_DoScheduleFullCompactionsWithManualValues(short_frequency, 0);
  ASSERT_EQ(compact_manager->num_scheduled_last_execution(), 2);
}

TEST_F(TabletSplitSingleServerITest, PostSplitCompactionScheduledOnTabletOpen) {
  constexpr auto kNumRows = kDefaultNumRows;

  // Create split children with incomplete post-split compaction metadata.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  ASSERT_OK(CreateSingleTabletAndSplit(kNumRows));

  ASSERT_EQ(ASSERT_RESULT(NumTestTableTabletPeersPostSplitCompacted()), 0);

  // Turning off the skip flag alone should not compact existing children until they are reopened.
  // Poll repeatedly to make sure the count stays at 0 throughout the wait period.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = false;
  {
    auto deadline = CoarseMonoClock::Now() + 1s * kTimeMultiplier;
    while (CoarseMonoClock::Now() < deadline) {
      ASSERT_EQ(ASSERT_RESULT(NumTestTableTabletPeersPostSplitCompacted()), 0);
      SleepFor(100ms);
    }
  }

  ASSERT_OK(cluster_->RestartSync());
  ASSERT_OK(WaitForTestTableTabletPeersPostSplitCompacted(15s * kTimeMultiplier));
  ASSERT_EQ(ASSERT_RESULT(NumTestTableTabletPeersPostSplitCompacted()), 2);
}

// Regression test for https://github.com/yugabyte/yugabyte-db/issues/34755.
TEST_F(TabletSplitSingleServerITest, PostSplitCompactionNoOpWhileParentFilesBeingCompacted) {
  constexpr int kNumBatches = 5;
  constexpr int kNumRowsPerBatch = 2000;
  constexpr auto kNumRows = kNumBatches * kNumRowsPerBatch;
  // Slow enough for the child's background compaction to still be running at the end of the
  // check below. Lower it if the test reports that the background compaction finished too early.
  constexpr int64_t kSlowCompactionRateBytesPerSec = 16_KB;
  const auto kCheckDuration = 3s * kTimeMultiplier;

  auto set_compaction_rate_limit = [](int64_t bytes_per_sec) {
    return SET_FLAG(
        TEST_rocksdb_compact_rate_limit_bytes_per_sec,
        static_cast<decltype(FLAGS_TEST_rocksdb_compact_rate_limit_bytes_per_sec)>(
            bytes_per_sec));
  };

  // The children run their post-split compaction only when the test triggers it below.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
  // No background compactions on the parent, so that it keeps one SST file per batch.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = 1000;

  CreateSingleTablet();
  auto min_hash = std::numeric_limits<docdb::DocKeyHash>::max();
  auto max_hash = std::numeric_limits<docdb::DocKeyHash>::min();
  for (int i = 0; i < kNumBatches; ++i) {
    const auto hash_range =
        ASSERT_RESULT(WriteRowsAndFlush(kNumRowsPerBatch, i * kNumRowsPerBatch + 1));
    min_hash = std::min(min_hash, hash_range.first);
    max_hash = std::max(max_hash, hash_range.second);
  }
  ASSERT_OK(CheckRowsCount(kNumRows));

  // The children are opened with these settings: a background compaction starts right after the
  // split, picks up all of the inherited files, and runs slowly enough to still hold them when the
  // post-split compaction runs.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = 2;
  ASSERT_OK(set_compaction_rate_limit(kSlowCompactionRateBytesPerSec));

  const docdb::DocKeyHash split_hash_code = (min_hash + max_hash) / 2;
  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2));

  struct Child {
    tablet::TabletPtr tablet;
    uint64_t file_number_upper_bound;
  };
  std::vector<Child> children;
  for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_->id())) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    ASSERT_FALSE(tablet->metadata()->rocksdb_parent_data_compacted());
    const auto upper_bound = tablet->metadata()->post_split_compaction_file_number_upper_bound();
    ASSERT_TRUE(upper_bound.has_value());
    ASSERT_GT(*upper_bound, 0U);
    children.push_back(Child{.tablet = tablet, .file_number_upper_bound = *upper_bound});
  }
  ASSERT_EQ(children.size(), 2U);

  // Returns the number of live files inherited from the parent and how many of them are currently
  // being compacted.
  auto inherited_files = [](const Child& child) {
    size_t num_inherited = 0;
    size_t num_being_compacted = 0;
    for (const auto& file : child.tablet->regular_db()->GetLiveFilesMetaData()) {
      if (file.name_id < child.file_number_upper_bound) {
        ++num_inherited;
        num_being_compacted += file.being_compacted;
      }
    }
    return std::make_pair(num_inherited, num_being_compacted);
  };

  // Wait for the background compaction to hold every inherited file, so that the post-split
  // compaction has nothing it can pick.
  for (const auto& child : children) {
    ASSERT_OK(LoggedWaitFor(
        [&inherited_files, &child] {
          const auto [num_inherited, num_being_compacted] = inherited_files(child);
          return num_inherited > 0 && num_being_compacted == num_inherited;
        },
        30s * kTimeMultiplier,
        Format("Background compaction holds all inherited files of $0",
               child.tablet->tablet_id())));
  }

  // Run the post-split compaction while the inherited files are held by the background compaction.
  // It picks nothing and completes as a no-op. Run it on separate threads so that the check below
  // does not depend on how long it takes.
  TestThreadHolder thread_holder;
  for (const auto& child : children) {
    thread_holder.AddThreadFunctor([tablet = child.tablet] {
      ASSERT_OK(tablet->ForceRocksDBCompact(
          rocksdb::CompactionReason::kPostSplitCompaction, docdb::SkipFlush::kTrue));
    });
  }
  // Lift the rate limit on any exit, so that the threads above don't wait for the slow
  // compactions. Declared after thread_holder so that it runs before the threads are joined.
  ScopeExit lift_rate_limit([&set_compaction_rate_limit] {
    // A negative value also applies its absolute value to the compactions already running.
    WARN_NOT_OK(set_compaction_rate_limit(-static_cast<int64_t>(1_GB)),
                "Failed to lift the compaction rate limit");
  });

  // While the inherited files are live, the parent data must not be reported as compacted, however
  // the post-split compaction above has completed.
  const auto deadline = CoarseMonoClock::Now() + kCheckDuration;
  while (CoarseMonoClock::Now() < deadline) {
    for (const auto& child : children) {
      // Read the flag before listing the files: the flag may only be set after the inherited files
      // are gone from the current version.
      const auto parent_data_compacted = child.tablet->metadata()->rocksdb_parent_data_compacted();
      const auto num_inherited = inherited_files(child).first;
      ASSERT_TRUE(num_inherited == 0 || !parent_data_compacted)
          << child.tablet->tablet_id() << " reports its parent data as compacted while it "
          << "still has " << num_inherited << " inherited files";
    }
    SleepFor(50ms);
  }

  // Make sure the background compaction was still holding the inherited files for the whole check,
  // i.e. the race above was actually exercised.
  for (const auto& child : children) {
    ASSERT_GT(inherited_files(child).first, 0U)
        << "Background compaction on " << child.tablet->tablet_id() << " finished too early, "
        << "lower kSlowCompactionRateBytesPerSec";
  }

  // Once the compactions finish, the parent data must be reported as compacted and no inherited
  // files may remain.
  ASSERT_OK(set_compaction_rate_limit(-static_cast<int64_t>(1_GB)));
  for (const auto& child : children) {
    ASSERT_OK(LoggedWaitFor(
        [&child] { return child.tablet->metadata()->rocksdb_parent_data_compacted(); },
        60s * kTimeMultiplier,
        Format("Parent data compacted on $0", child.tablet->tablet_id())));
    ASSERT_EQ(inherited_files(child).first, 0U);
  }
  thread_holder.JoinAll();
  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows));
}

TEST_F(TabletSplitSingleServerITest, TabletServerOrphanedPostSplitData) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  constexpr auto kNumRows = 2000;

  auto source_tablet_id = CreateSingleTabletAndSplit(kNumRows);

  // Try to call GetSplitKey RPC on each child tablet that resulted from the split above
  const auto& peers = ListTableActiveTabletPeers(cluster_.get(), table_->id());
  ASSERT_EQ(peers.size(), 2);

  for (const auto& peer : peers) {
      // Send RPC to child tablet.
      auto resp = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(peer->tablet_id()));

      // Validate response
      EXPECT_TRUE(resp.has_error());
      EXPECT_TRUE(resp.error().has_status());
      EXPECT_TRUE(resp.error().status().has_message());
      EXPECT_EQ(resp.error().status().code(),
                yb::AppStatusPB::ErrorCode::AppStatusPB_ErrorCode_ILLEGAL_STATE);
      EXPECT_EQ(resp.error().status().message(), "Tablet has orphaned post-split data");
  }
}

TEST_F(TabletSplitSingleServerITest, TabletServerSplitAlreadySplitTablet) {
  constexpr auto kNumRows = 2000;

  CreateSingleTablet();
  auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  auto tablet_peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  const auto tserver_uuid = tablet_peer->permanent_uuid();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  const auto source_tablet_id = ASSERT_RESULT(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(
      /* expected_non_split_tablets =*/ kDefaultNumSplitParts, /* expected_split_tablets = */ 1));

  auto send_split_request = [this, &tserver_uuid, &source_tablet_id]()
      -> Result<tserver::SplitTabletResponsePB> {
    auto tserver = cluster_->mini_tablet_server(0);
    auto ts_admin_service_proxy = std::make_unique<tserver::TabletServerAdminServiceProxy>(
      proxy_cache_.get(), HostPort::FromBoundEndpoint(tserver->bound_rpc_addr()));
    tablet::SplitTabletRequestPB req;
    req.set_dest_uuid(tserver_uuid);
    req.set_tablet_id(source_tablet_id);
    req.set_deprecated_new_tablet1_id(Format("$0$1", source_tablet_id, "1"));
    req.set_deprecated_new_tablet2_id(Format("$0$1", source_tablet_id, "2"));
    req.set_deprecated_split_partition_key("abc");
    req.set_deprecated_split_encoded_key("def");
    req.add_new_tablet_ids(req.deprecated_new_tablet1_id());
    req.add_new_tablet_ids(req.deprecated_new_tablet2_id());
    req.add_split_partition_keys(req.deprecated_split_partition_key());
    req.add_split_encoded_keys(req.deprecated_split_encoded_key());
    rpc::RpcController controller;
    controller.set_timeout(kRpcTimeout);
    tserver::SplitTabletResponsePB resp;
    RETURN_NOT_OK(ts_admin_service_proxy->SplitTablet(req, &resp, &controller));
    return resp;
  };

  // If the parent tablet is still around, this should trigger an AlreadyPresent error
  auto resp = ASSERT_RESULT(send_split_request());
  EXPECT_TRUE(resp.has_error());
  EXPECT_TRUE(StatusFromPB(resp.error().status()).IsAlreadyPresent()) << resp.error().DebugString();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets =*/ kDefaultNumSplitParts));

  // If the parent tablet has been cleaned up or is still being cleaned up, this should trigger
  // a Not Found error or a Not Running error correspondingly.
  resp = ASSERT_RESULT(send_split_request());
  EXPECT_TRUE(resp.has_error());
  EXPECT_TRUE(
      StatusFromPB(resp.error().status()).IsNotFound() ||
      resp.error().code() == tserver::TabletServerErrorPB::TABLET_NOT_FOUND ||
      resp.error().code() == tserver::TabletServerErrorPB::TABLET_NOT_RUNNING)
      << resp.error().DebugString();
}

Status TabletSplitSingleServerITest::TestSplitBeforeParentDeletion(bool hide_only) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  const int kNumRows = 1000;
  CreateSingleTablet();
  if (hide_only) {
    auto snapshot_util = std::make_unique<client::SnapshotTestUtil>();
    snapshot_util->SetProxy(&client_->proxy_cache());
    snapshot_util->SetCluster(cluster_.get());
    VERIFY_RESULT(
      snapshot_util->CreateSchedule(table_, kTableName.namespace_type(),
                                    kTableName.namespace_name()));
}

  const auto split_hash_code = VERIFY_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  const auto parent_tablet_id = VERIFY_RESULT(SplitTabletAndValidate(split_hash_code, kNumRows));
  auto child_ids = ListActiveTabletIdsForTable(cluster_.get(), table_->id());

  auto resp = VERIFY_RESULT(SendMasterRpcSyncSplitTablet(*child_ids.begin()));
  SCHECK(resp.has_error(), RuntimeError,
         "Splitting should fail while parent tablet is not hidden / deleted.");

  // Allow parent tablet to be deleted, and verify that the child tablet can be split.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;
  auto catalog_mgr = VERIFY_RESULT(catalog_manager());
  RETURN_NOT_OK(WaitFor([&]() -> Result<bool> {
    auto parent = catalog_mgr->GetTabletInfo(parent_tablet_id);
    if (!parent.ok()) {
      if (parent.status().IsDeleted() || parent.status().IsNotFound()) {
        return true;
      }
      return parent.status();
    }
    auto parent_lock = parent.get()->LockForRead();
    return hide_only ? parent_lock->is_hidden() : parent_lock->is_deleted();
  }, 10s * kTimeMultiplier, "Wait for parent to be hidden / deleted."));
  resp = VERIFY_RESULT(SendMasterRpcSyncSplitTablet(*child_ids.begin()));
  SCHECK(!resp.has_error(), RuntimeError,
         "Splitting should succeed once parent tablet is hidden / deleted.");
  return Status::OK();
  }

TEST_F(TabletSplitSingleServerITest, SplitBeforeParentDeleted) {
  ASSERT_OK(TestSplitBeforeParentDeletion(false /* hide_only */));
}

TEST_F(TabletSplitSingleServerITest, SplitBeforeParentHidden) {
  ASSERT_OK(TestSplitBeforeParentDeletion(true /* hide_only */));
}

// Test scenario of GH issue: https://github.com/yugabyte/yugabyte-db/issues/14005
// 1. Parent tablet leader received and replicated the WRITE_OP 1
//    but the client didn't get response.
// 2. The client retried WRITE_OP 1 and gets TABLET_SPLIT.
// 3. The client prepared WRITE_OP 2 to the child tablet and cause duplication.
void TabletSplitSingleServerITest::TestRetryableWrite() {
  auto kNumRows = 2;
  CreateSingleTablet();

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));

  auto peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  ASSERT_OK(peer->log()->AllocateSegmentAndRollOver());

  if (FLAGS_enable_flush_retryable_requests) {
    // Wait retryable requests flushed to disk.
    ASSERT_OK(WaitFor([&] {
      return peer->TEST_HasBootstrapStateOnDisk();
    }, 10s, "retryable requests flushed to disk"));
  }

#ifndef NDEBUG
  SyncPoint::GetInstance()->LoadDependency({
      {"AsyncRpc::Finished:SetTimedOut:1",
       "TabletSplitSingleServerITest::TestRetryableWrite:WaitForSetTimedOut"},
      {"TabletSplitSingleServerITest::TestRetryableWrite:RowDeleted",
       "AsyncRpc::Finished:SetTimedOut:2"}
  });

  SyncPoint::GetInstance()->EnableProcessing();
#endif

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = true;
  // Start a new thread for writing a new row.
  std::thread th([&] {
    CHECK_OK(WriteRow(NewSession(), kNumRows + 1, kNumRows + 1));
  });

  // Wait for 1.4 is replicated.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(peer->GetRaftConsensus())->GetLastCommittedOpId().index ==
               kNumRows + 2;
      },
      10s, "the third row is replicated"));

  TEST_SYNC_POINT("TabletSplitSingleServerITest::TestRetryableWrite:WaitForSetTimedOut");

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = false;

  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(2, 0, 1));

  // Delete the new row, if retryable request causes duplication, will write it back.
  ASSERT_OK(DeleteRow(NewSession(), kNumRows + 1));

  TEST_SYNC_POINT("TabletSplitSingleServerITest::TestRetryableWrite:RowDeleted");

  th.join();

  // The new row should be deleted.
  ASSERT_OK(CheckRowsCount(kNumRows));

#ifndef NDEBUG
     SyncPoint::GetInstance()->DisableProcessing();
     SyncPoint::GetInstance()->ClearTrace();
#endif // NDEBUG
}

TEST_F(TabletSplitSingleServerITest, TestRetryableWrite) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_copy_retryable_requests_from_parent) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_flush_retryable_requests) = false;
  TestRetryableWrite();
}

TEST_F(TabletSplitSingleServerITest, TestRetryableWriteWithCopyingFromParent) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_copy_retryable_requests_from_parent) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_flush_retryable_requests) = false;
  TestRetryableWrite();
}

TEST_F(TabletSplitSingleServerITest, TestRetryableWriteWithPersistedStructure) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_copy_retryable_requests_from_parent) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_flush_retryable_requests) = true;
  TestRetryableWrite();
}

void TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart(
    bool flush_child_bootstrap_state) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_copy_retryable_requests_from_parent) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_flush_retryable_requests) = true;

  constexpr int kNumRows = 2;
  CreateSingleTablet();
  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  const auto parent_peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  const auto parent_tablet_id = parent_peer->tablet_id();

  ASSERT_OK(SplitSingleTablet(split_hash_code));
  ASSERT_OK(WaitForTabletSplitCompletion(2, 1, 1));
  const auto child_peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  ASSERT_EQ(child_peers.size(), 2);
  ASSERT_OK(WriteRow(NewSession(), kNumRows + 1, 0));
  std::vector<OpId> child_committed_op_ids;
  for (const auto& child_peer : child_peers) {
    child_committed_op_ids.push_back(
        ASSERT_RESULT(child_peer->GetRaftConsensus())->GetLastCommittedOpId());
  }

#ifndef NDEBUG
  SyncPoint::GetInstance()->LoadDependency({
      {"AsyncRpc::Finished:SetTimedOut:1",
       "TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart:WriteTimedOut"},
      {"TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart:RetryWrite",
       "AsyncRpc::Finished:SetTimedOut:2"},
  });
  SyncPoint::GetInstance()->EnableProcessing();
#endif

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = true;
  Status write_status;
  std::thread write_thread([&] {
    write_status = ResultToStatus(WriteRow(NewSession(), kNumRows + 1, kNumRows + 1));
  });
  auto write_thread_cleanup = ScopeExit([&] {
    if (write_thread.joinable()) {
      // Releases the client if a check failed before the retry was allowed.
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = false;
      TEST_SYNC_POINT(
          "TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart:RetryWrite");
      write_thread.join();
    }
#ifndef NDEBUG
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearTrace();
#endif
  });

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (size_t i = 0; i != child_peers.size(); ++i) {
          if (VERIFY_RESULT(child_peers[i]->GetRaftConsensus())->GetLastCommittedOpId() >
              child_committed_op_ids[i]) {
            return true;
          }
        }
        return false;
      },
      10s * kTimeMultiplier, "post-split update is applied"));
  TEST_SYNC_POINT(
      "TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart:WriteTimedOut");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = false;

  for (const auto& child_peer : child_peers) {
    if (flush_child_bootstrap_state) {
      ASSERT_OK(child_peer->log()->AllocateSegmentAndRollOver());
      ASSERT_OK(WaitFor([&] { return child_peer->TEST_HasBootstrapStateOnDisk(); },
                        10s * kTimeMultiplier, "child retryable requests flushed to disk"));
    } else {
      ASSERT_FALSE(child_peer->TEST_HasBootstrapStateOnDisk());
    }
    ASSERT_OK(ASSERT_RESULT(child_peer->shared_tablet())->Flush(
        tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_wait_for_split_parent_running_on_open) = true;
  // Both waiting children plus the parent each need a bootstrap thread.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablets_to_open_simultaneously) = 3;
  auto* tablet_server = cluster_->mini_tablet_server(0);
  ASSERT_OK(tablet_server->Restart());
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto peer = tablet_server->server()->tablet_manager()->GetTablet(parent_tablet_id);
        return peer.ok() && (*peer)->state() == tablet::RaftGroupStatePB::RUNNING;
      },
      10s * kTimeMultiplier, "split parent is running"));
  ASSERT_OK(WaitFor(
      [&] { return ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id()).size() == 2; },
      10s * kTimeMultiplier, "split children are running after restart"));

  ASSERT_OK(DeleteRow(NewSession(), kNumRows + 1));
  TEST_SYNC_POINT(
      "TabletSplitSingleServerITest::TestRetryableWriteAfterSplitChildRestart:RetryWrite");
  write_thread.join();
  ASSERT_OK(write_status);

  ASSERT_OK(CheckRowsCount(kNumRows));
}

TEST_F(TabletSplitSingleServerITest, YB_DEBUG_ONLY_TEST(RetryableWriteAfterSplitChildRestart)) {
  TestRetryableWriteAfterSplitChildRestart(/* flush_child_bootstrap_state= */ true);
}

TEST_F(TabletSplitSingleServerITest,
       YB_DEBUG_ONLY_TEST(RetryableWriteAfterSplitChildRestartWithoutFlush)) {
  TestRetryableWriteAfterSplitChildRestart(/* flush_child_bootstrap_state= */ false);
}

TEST_F(TabletSplitExternalMiniClusterITest, Simple) {
  CreateSingleTablet();
  CHECK_OK(WriteRowsAndFlush());
  auto tablet_id = CHECK_RESULT(GetOnlyTestTabletId());
  CHECK_OK(SplitTablet(tablet_id));
  ASSERT_OK(WaitForTablets(3));
}

TEST_F(TabletSplitExternalMiniClusterITest, CrashMasterDuringSplit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) =
    FLAGS_heartbeat_interval_ms + 1000;

  ASSERT_OK(SplitTabletCrashMaster(false, nullptr));
}

TEST_F(TabletSplitExternalMiniClusterITest, CrashMasterCheckConsistentPartitionKeys) {
  // Tests that when master crashes during a split and a new split key is used
  // we will revert to an older boundary used by the inital split
  // Used to validate the fix for: https://github.com/yugabyte/yugabyte-db/issues/8148
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) =
    FLAGS_heartbeat_interval_ms + 1000;

  string split_partition_key;
  ASSERT_OK(SplitTabletCrashMaster(true, &split_partition_key));

  auto tablets = CHECK_RESULT(ListTablets());
  ASSERT_EQ(tablets.size(), 2);
  auto part = tablets.at(0).tablet_status().partition();
  auto part2 = tablets.at(1).tablet_status().partition();

  // check that both partitions have the same boundary
  if (part.partition_key_end() == part2.partition_key_start() && part.partition_key_end() != "") {
    ASSERT_EQ(part.partition_key_end(), split_partition_key);
  } else {
    ASSERT_EQ(part.partition_key_start(), split_partition_key);
    ASSERT_EQ(part2.partition_key_end(), split_partition_key);
  }
}

TEST_F(TabletSplitExternalMiniClusterITest, FaultedSplitNodeRejectsRemoteBootstrap) {
  constexpr int kTabletSplitInjectDelayMs = 20000 * kTimeMultiplier;
  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush());
  const auto tablet_id = CHECK_RESULT(GetOnlyTestTabletId());

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  const auto healthy_follower_idx = (leader_idx + 1) % 3;
  const auto faulted_follower_idx = (leader_idx + 2) % 3;

  auto faulted_follower = cluster_->tablet_server(faulted_follower_idx);
  ASSERT_OK(cluster_->SetFlag(
      faulted_follower, "TEST_crash_before_apply_tablet_split_op", "true"));

  ASSERT_OK(SplitTablet(tablet_id));
  ASSERT_OK(cluster_->WaitForTSToCrash(faulted_follower));

  ASSERT_OK(faulted_follower->Restart(ExternalMiniClusterOptions::kDefaultStartCqlProxy, {
    std::make_pair(
        "TEST_apply_tablet_split_inject_delay_ms", Format("$0", kTabletSplitInjectDelayMs))
  }));

  consensus::StartRemoteBootstrapRequestPB req;
  req.set_split_parent_tablet_id(tablet_id);
  req.set_dest_uuid(faulted_follower->uuid());
  // We put some bogus values for these next two required fields.
  req.set_tablet_id("::std::string &&value");
  req.set_bootstrap_source_peer_uuid("abcdefg");
  consensus::StartRemoteBootstrapResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(kRpcTimeout);
  auto s = cluster_->GetConsensusProxy(faulted_follower).StartRemoteBootstrap(req, &resp, &rpc);
  EXPECT_OK(s);
  EXPECT_TRUE(resp.has_error());
  EXPECT_EQ(resp.error().code(), tserver::TabletServerErrorPB::TABLET_SPLIT_PARENT_STILL_LIVE);

  SleepFor(1ms * kTabletSplitInjectDelayMs);
  EXPECT_OK(WaitForTablets(2));
  EXPECT_OK(WaitForTablets(2, faulted_follower_idx));

  // After the delayed split apply, the faulted follower's child replicas may fail to bootstrap
  // locally ("Found rowsets but no log segments") and are recovered by the child leaders evicting
  // the FAILED replica and re-replicating it via remote bootstrap. A freshly re-bootstrapped
  // replica rejoins the config as PRE_VOTER and is only later promoted to VOTER once it catches up.
  // Shutting down the healthy follower below leaves a child tablet with quorum only if the faulted
  // follower is already a committed VOTER; while it is still a PRE_VOTER the child is left with a
  // single voter, cannot elect a leader, and the write never succeeds. So wait until the faulted
  // follower is a committed VOTER in both child tablets while all three servers are still up.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto tablets = VERIFY_RESULT(cluster_->GetTablets(faulted_follower));
    size_t voter_children = 0;
    for (const auto& tablet : tablets) {
      if (tablet.table_name() != table_->name().table_name() || tablet.tablet_id() == tablet_id) {
        continue;
      }
      consensus::GetConsensusStateRequestPB cstate_req;
      consensus::GetConsensusStateResponsePB cstate_resp;
      rpc::RpcController controller;
      controller.set_timeout(kRpcTimeout);
      cstate_req.set_dest_uuid(faulted_follower->uuid());
      cstate_req.set_tablet_id(tablet.tablet_id());
      cstate_req.set_type(consensus::CONSENSUS_CONFIG_COMMITTED);
      if (!cluster_->GetConsensusProxy(faulted_follower)
               .GetConsensusState(cstate_req, &cstate_resp, &controller).ok() ||
          cstate_resp.has_error()) {
        return false;
      }
      for (const auto& peer : cstate_resp.cstate().config().peers()) {
        if (peer.permanent_uuid() == faulted_follower->uuid() &&
            peer.member_type() == consensus::PeerMemberType::VOTER) {
          ++voter_children;
        }
      }
    }
    return voter_children == 2;
  }, 60s * kTimeMultiplier, "Wait for faulted follower to become a voter in both child tablets"));

  // By shutting down the healthy follower and writing rows to the table, we ensure the faulted
  // follower is eventually able to rejoin the raft group.
  auto healthy_follower = cluster_->tablet_server(healthy_follower_idx);
  healthy_follower->Shutdown();
  EXPECT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows(10).ok();
  }, 20s * kTimeMultiplier, "Write rows after requiring faulted follower."));

  ASSERT_OK(healthy_follower->Restart());
}

TEST_F(TabletSplitExternalMiniClusterITest, CrashesAfterChildLogCopy) {
  ASSERT_OK(cluster_->SetFlagOnMasters("unresponsive_ts_rpc_retry_limit", "0"));

  CreateSingleTablet();
  CHECK_OK(WriteRowsAndFlush());
  const auto tablet_id = CHECK_RESULT(GetOnlyTestTabletId());

  // We will fault one of the non-leader servers after it performs a WAL Log copy from parent to
  // the first child, but before it can mark the child as TABLET_DATA_READY.
  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  const auto faulted_follower_idx = (leader_idx + 2) % 3;
  const auto non_faulted_follower_idx = (leader_idx + 1) % 3;

  auto faulted_follower = cluster_->tablet_server(faulted_follower_idx);
  CHECK_OK(cluster_->SetFlag(
      faulted_follower, "TEST_fault_crash_in_split_after_log_copied", "1.0"));

  CHECK_OK(SplitTablet(tablet_id));
  CHECK_OK(cluster_->WaitForTSToCrash(faulted_follower));

  CHECK_OK(faulted_follower->Restart());

  ASSERT_OK(cluster_->WaitForTabletsRunning(faulted_follower, 20s * kTimeMultiplier));
  ASSERT_OK(WaitForTablets(3));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows().ok();
  }, 20s * kTimeMultiplier, "Write rows after faulted follower resurrection."));

  auto non_faulted_follower = cluster_->tablet_server(non_faulted_follower_idx);
  non_faulted_follower->Shutdown();
  CHECK_OK(cluster_->WaitForTSToCrash(non_faulted_follower));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows().ok();
  }, 20s * kTimeMultiplier, "Write rows after requiring bootstraped node consensus."));

  CHECK_OK(non_faulted_follower->Restart());
}

class TabletSplitExternalMiniClusterCrashITest :
    public TabletSplitExternalMiniClusterITest,
    public testing::WithParamInterface<std::string> {
 public:
  void TestCrashServer(ExternalTabletServer *const server_to_crash, const TabletId& tablet_id) {
    ASSERT_OK(cluster_->SetFlag(
        server_to_crash, GetParam(), "true"));

    CHECK_OK(SplitTablet(tablet_id));
    CHECK_OK(cluster_->WaitForTSToCrash(server_to_crash));
  }
};

TEST_P(TabletSplitExternalMiniClusterCrashITest, CrashLeaderTest) {
  // Test crashing tserver hosting the tablet leader at different point
  // during tablet splitting and restart.
  CreateSingleTablet();
  CHECK_OK(WriteRowsAndFlush());

  const auto tablet_id = CHECK_RESULT(GetOnlyTestTabletId());
  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto* const leader = cluster_->tablet_server(leader_idx);

  TestCrashServer(leader, tablet_id);

  CHECK_OK(leader->Restart());
  ASSERT_OK(cluster_->WaitForTabletsRunning(leader, 20s * kTimeMultiplier));

  ASSERT_OK(WaitForTabletsExcept(2, leader_idx, tablet_id));

  // Wait for both child tablets have leaders elected.
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  auto tablet_ids = CHECK_RESULT(GetTestTableTabletIds());
  for (const auto& id : tablet_ids) {
    if (id != tablet_id) {
      itest::TServerDetails *leader_ts = nullptr;
      ASSERT_OK(itest::FindTabletLeader(ts_map, id, 20s * kTimeMultiplier, &leader_ts));
    }
  }

  // Check number of rows is correct after recovery.
  ASSERT_OK(CheckRowsCount(kDefaultNumRows));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows(kDefaultNumRows, kDefaultNumRows + 1).ok();
  }, 20s * kTimeMultiplier, "Write rows after faulted leader resurrection."));

  ASSERT_OK(CheckRowsCount(kDefaultNumRows * 2));
  CheckTableKeysInRange(kDefaultNumRows * 2);
}

class TabletSplitRemoteBootstrapEnabledTest : public TabletSplitExternalMiniClusterITest {
 protected:
  void SetFlags() override {
    TabletSplitExternalMiniClusterITest::SetFlags();
    mini_cluster_opt_.extra_tserver_flags.push_back(
        "--TEST_disable_post_split_tablet_rbs_check=true");
  }
};

TEST_F(TabletSplitRemoteBootstrapEnabledTest, TestSplitAfterFailedRbsCreatesDirectories) {
  const auto kApplyTabletSplitDelay = 15s * kTimeMultiplier;

  const auto get_tablet_meta_dirs =
      [this](ExternalTabletServer* node) -> Result<std::vector<string>> {
    auto tablet_meta_dirs = VERIFY_RESULT(env_->GetChildren(
        JoinPathSegments(node->GetRootDir(), "yb-data", "tserver", "tablet-meta"),
        ExcludeDots::kTrue));
    std::sort(tablet_meta_dirs.begin(), tablet_meta_dirs.end());
    return tablet_meta_dirs;
  };

  const auto wait_for_same_tablet_metas =
      [&get_tablet_meta_dirs]
      (ExternalTabletServer* node_1, ExternalTabletServer* node_2) -> Status {
    return WaitFor([node_1, node_2, &get_tablet_meta_dirs]() -> Result<bool> {
      auto node_1_metas = VERIFY_RESULT(get_tablet_meta_dirs(node_1));
      auto node_2_metas = VERIFY_RESULT(get_tablet_meta_dirs(node_2));
      LOG(INFO) << "node_1_metas: " << AsString(node_1_metas);
      LOG(INFO) << "node_2_metas: " << AsString(node_2_metas);
      if (node_1_metas.size() != node_2_metas.size()) {
        return false;
      }
      for (size_t i = 0; i < node_2_metas.size(); ++i) {
        if (node_1_metas.at(i) != node_2_metas.at(i)) {
          return false;
        }
      }
      return true;
    }, 5s * kTimeMultiplier, "Waiting for nodes to have same set of tablet metas.");
  };

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush());
  const auto tablet_id = CHECK_RESULT(GetOnlyTestTabletId());

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  const auto leader = cluster_->tablet_server(leader_idx);
  const auto healthy_follower_idx = (leader_idx + 1) % 3;
  const auto healthy_follower = cluster_->tablet_server(healthy_follower_idx);
  const auto faulted_follower_idx = (leader_idx + 2) % 3;
  const auto faulted_follower = cluster_->tablet_server(faulted_follower_idx);
  // TODO: Wait for the tablet to be replicated before we send a split request.
  // Make one node fail on tablet split, and ensure the leader does not remote bootstrap to it at
  // first.
  ASSERT_OK(cluster_->SetFlag(
      faulted_follower, "TEST_crash_before_apply_tablet_split_op", "true"));
  ASSERT_OK(cluster_->SetFlag(leader, "TEST_enable_remote_bootstrap", "false"));
  ASSERT_OK(SplitTablet(tablet_id));
  ASSERT_OK(cluster_->WaitForTSToCrash(faulted_follower));

  // Once split is applied on two nodes, re-enable remote bootstrap before restarting the faulted
  // node. Ensure that remote bootstrap requests can be retried until the faulted node is up.
  ASSERT_OK(WaitForTablets(3, leader_idx));
  ASSERT_OK(WaitForTablets(3, healthy_follower_idx));
  ASSERT_OK(wait_for_same_tablet_metas(leader, healthy_follower));
  ASSERT_OK(cluster_->SetFlagOnMasters("unresponsive_ts_rpc_retry_limit", "100"));
  ASSERT_OK(cluster_->SetFlag(leader, "TEST_enable_remote_bootstrap", "true"));

  // Restart the faulted node. Ensure it waits a long time in ApplyTabletSplit to allow a remote
  // bootstrap request to come in and create a directory for the subtablets before returning error.
  ASSERT_OK(faulted_follower->Restart(ExternalMiniClusterOptions::kDefaultStartCqlProxy, {
    std::make_pair(
        "TEST_apply_tablet_split_inject_delay_ms",
        Format("$0", MonoDelta(kApplyTabletSplitDelay).ToMilliseconds())),
    std::make_pair("TEST_simulate_already_present_in_remote_bootstrap", "true"),
    std::make_pair("TEST_crash_before_apply_tablet_split_op", "false"),
  }));

  // Once the faulted node has the same tablet metas written to disk as the leader, disable remote
  // bootstrap to avoid registering transition status for the subtablets.
  ASSERT_OK(wait_for_same_tablet_metas(leader, faulted_follower));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_enable_remote_bootstrap", "false"));

  // Sleep some time to allow the ApplyTabletSplit pause to run out, and then ensure we have healthy
  // subtablets at the formerly faulted follower node.
  std::this_thread::sleep_for(kApplyTabletSplitDelay);
  EXPECT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows().ok();
  }, 10s * kTimeMultiplier, "Write rows after faulted follower resurrection."));
  cluster_->Shutdown();
}

class TabletSplitRbsTest : public TabletSplitExternalMiniClusterITest {
 protected:
  void SetFlags() override {
    TabletSplitExternalMiniClusterITest::SetFlags();

    // Disable leader moves.
    mini_cluster_opt_.extra_master_flags.push_back("--load_balancer_max_concurrent_moves=0");
  }
};

// TODO(tsplit): should be RemoteBootstrapsFromNodeWithNotAppliedSplitOp, but not renaming now to
// have common test results history.
TEST_F_EX(
    TabletSplitExternalMiniClusterITest, RemoteBootstrapsFromNodeWithUncommittedSplitOp,
    TabletSplitRbsTest) {
  // If a new tablet is created and split with one node completely uninvolved, then when that node
  // rejoins it will have to do a remote bootstrap.

  const auto kWaitForTabletsRunningTimeout = 20s * kTimeMultiplier;
  const auto server_to_bootstrap_idx = 0;

  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));

  CreateSingleTablet();
  const auto source_tablet_id = CHECK_RESULT(GetOnlyTestTabletId());
  LOG(INFO) << "Source tablet ID: " << source_tablet_id;

  // Delete tablet on server_to_bootstrap and shutdown server, so it will be RBSed after SPLIT_OP
  // is Raft-committed on the leader.
  auto* const server_to_bootstrap = cluster_->tablet_server(server_to_bootstrap_idx);
  auto* ts_details_to_bootstrap = ts_map[server_to_bootstrap->uuid()].get();
  ASSERT_OK(
      itest::WaitUntilTabletRunning(ts_details_to_bootstrap, source_tablet_id, kRpcTimeout));
  // We might need to retry attempt to delete tablet if tablet state transition is not yet
  // completed even after it is running.
  ASSERT_OK(WaitFor(
      [&source_tablet_id, ts_details_to_bootstrap]() -> Result<bool> {
        const auto s = itest::DeleteTablet(
            ts_details_to_bootstrap, source_tablet_id, tablet::TABLET_DATA_TOMBSTONED, std::nullopt,
            kRpcTimeout);
        if (s.ok()) {
          return true;
        }
        if (s.IsAlreadyPresent()) {
          return false;
        }
        return s;
      },
      10s * kTimeMultiplier, Format("Delete parent tablet on $0", server_to_bootstrap->uuid())));
  server_to_bootstrap->Shutdown();
  ASSERT_OK(cluster_->WaitForTSToCrash(server_to_bootstrap));

  ASSERT_OK(WriteRows());

  // With enable_leader_failure_detection=false when creating child tablets on leader and
  // other_follower, Only child tablet peer on server_to_bootstrap can detect leader failure.
  // If hinted leader is not disabled, it's possible that:
  // 1) child tablet leader is elected on other_follower
  // 2) other_follower crash
  // 3) server_to_bootstrap detects leader failure, but its log is behind old leader's log,
  //    so we can't elect a leader for child tablet.
  ASSERT_OK(cluster_->SetFlag(
      cluster_->GetLeaderMaster(), "use_create_table_leader_hint", "false"));

  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    auto* ts = cluster_->tablet_server(i);
    if (i != server_to_bootstrap_idx) {
      ASSERT_OK(cluster_->WaitForAllIntentsApplied(ts, 15s * kTimeMultiplier));
      ASSERT_OK(ts->FlushTablets({source_tablet_id}));
      // Prevent leader changes.
      ASSERT_OK(cluster_->SetFlag(ts, "TEST_do_not_start_election_test_only", "true"));
    }
  }

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(source_tablet_id));

  const auto other_follower_idx = 3 - leader_idx - server_to_bootstrap_idx;
  auto* const other_follower = cluster_->tablet_server(other_follower_idx);

  auto* const leader = cluster_->tablet_server(leader_idx);

  // We need to pause leader on UpdateMajorityReplicated for SPLIT_OP, not for previous OPs, so
  // wait for tablet to be quiet.
  ASSERT_OK(WaitTServerToBeQuietOnTablet(ts_map[leader->uuid()].get(), source_tablet_id));

  // We want the leader to not apply the split operation for now, but commit it, so RBSed node
  // replays it.
  ASSERT_OK(cluster_->SetFlag(
      leader, "TEST_pause_update_majority_replicated", "true"));

  ASSERT_OK(SplitTablet(source_tablet_id));

  LOG(INFO) << "Restarting server to bootstrap: " << server_to_bootstrap->uuid();
  // Delaying RBS WAL downloading to start after leader marked SPLIT_OP as Raft-committed.
  // By the time RBS starts to download WAL, RocksDB is already downloaded, so flushed op ID will
  // be less than SPLIT_OP ID, so it will be replayed by server_to_bootstrap.
  // It is also correct and expected to get an error "Tablet ... is not ready as RBS source"
  // after https://github.com/yugabyte/yugabyte-db/issues/27056 is fixed.
  LogWaiter log_waiter(
    server_to_bootstrap,
    {
      source_tablet_id + ": Pausing due to flag TEST_pause_rbs_before_download_wal",
      Format("Tablet $0 is not ready as RBS source", source_tablet_id)
    });
  ASSERT_OK(server_to_bootstrap->Restart(
      ExternalMiniClusterOptions::kDefaultStartCqlProxy,
      {std::make_pair("TEST_pause_rbs_before_download_wal", "true")}));
  ASSERT_OK(log_waiter.WaitFor(30s * kTimeMultiplier));

  // Resume leader to mark SPLIT_OP as Raft-committed.
  ASSERT_OK(cluster_->SetFlag(
      leader, "TEST_pause_update_majority_replicated", "false"));

  // Wait for SPLIT_OP to apply at leader.
  ASSERT_OK(WaitForTabletsExcept(2, leader_idx, source_tablet_id));

  // Resume RBS.
  ASSERT_OK(cluster_->SetFlag(
      server_to_bootstrap, "TEST_pause_rbs_before_download_wal", "false"));

  // Wait until server_to_bootstrap has parent replica fully opened and split-completed, regardless
  // of whether SPLIT_OP was replayed locally after RBS or was already reflected in the downloaded
  // superblock.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto tablets = VERIFY_RESULT(cluster_->ListTablets(server_to_bootstrap));
        for (const auto& tablet : tablets.status_and_schema()) {
          const auto& status = tablet.tablet_status();
          if (status.tablet_id() == source_tablet_id &&
              status.state() == tablet::RaftGroupStatePB::RUNNING &&
              status.tablet_data_state() == tablet::TABLET_DATA_SPLIT_COMPLETED) {
            return true;
          }
        }
        return false;
      },
      15s * kTimeMultiplier,
      Format(
          "Waiting for parent tablet $0 to become split-completed on server $1", source_tablet_id,
          server_to_bootstrap->uuid())));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_do_not_start_election_test_only", "false"));

  // Wait for both children to be registered on server_to_bootstrap, otherwise
  // WaitForTabletsRunning returns before their remote bootstrap starts and other_follower could be
  // taken down below while still being an RBS source for a child.
  ASSERT_OK(WaitForTabletsExcept(2, server_to_bootstrap_idx, source_tablet_id));
  ASSERT_OK(cluster_->WaitForTabletsRunning(server_to_bootstrap, kWaitForTabletsRunningTimeout));

  ASSERT_OK(cluster_->WaitForTabletsRunning(leader, kWaitForTabletsRunningTimeout));

  ASSERT_OK(WaitForTabletsExcept(2, other_follower_idx, source_tablet_id));
  ASSERT_OK(cluster_->WaitForTabletsRunning(other_follower, kWaitForTabletsRunningTimeout));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows().ok();
  }, 20s * kTimeMultiplier, "Write rows after split."));

  other_follower->Shutdown();
  ASSERT_OK(cluster_->WaitForTSToCrash(other_follower));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return WriteRows().ok();
  }, 20s * kTimeMultiplier, "Write rows after requiring bootstraped node consensus."));

  ASSERT_OK(other_follower->Restart());
}

class TabletSplitReplaceNodeITest : public TabletSplitExternalMiniClusterITest {
 protected:
  void SetFlags() override {
    TabletSplitExternalMiniClusterITest::SetFlags();

    for (const auto& tserver_flag : std::initializer_list<std::string>{
        // We want to test behavior of the source tablet, so setting up to skip deleting it.
        "--TEST_skip_deleting_split_tablets=true",
        // Reduce follower_unavailable_considered_failed_sec, so offline tserver is evicted
        // from Raft group faster.
        Format("--follower_unavailable_considered_failed_sec=$0", 5 * kTimeMultiplier)
      }) {
      mini_cluster_opt_.extra_tserver_flags.push_back(tserver_flag);
    }

    for (const auto& master_flag : {
        // Should be less than follower_unavailable_considered_failed_sec, so load balancer
        // doesn't go into infinite loop trying to add failed follower back.
        "--tserver_unresponsive_timeout_ms=3000",
        // To speed up load balancing:
        // - Allow more concurrent adds/removes, so we deal with transaction status tablets
        // faster.
        "--load_balancer_max_concurrent_adds=10", "--load_balancer_max_concurrent_removals=10",
        // To speed up test in case of intermittent failures due to leader re-elections.
        "--retrying_ts_rpc_max_delay_ms=1000",
      }) {
      mini_cluster_opt_.extra_master_flags.push_back(master_flag);
    }
  }
};

TEST_F_EX(
    TabletSplitExternalMiniClusterITest, ReplaceNodeForParentTablet, TabletSplitReplaceNodeITest) {
  constexpr auto kReplicationFactor = 3;
  constexpr auto kNumRows = kDefaultNumRows;

  CreateSingleTablet();
  ASSERT_OK(WriteRows(kNumRows));
  const auto source_tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  LOG(INFO) << "Source tablet ID: " << source_tablet_id;

  // Wait until WRITE_OP is replicated across all peers.
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  ASSERT_OK(itest::WaitForServerToBeQuiet(10s * kTimeMultiplier, ts_map, source_tablet_id,
      /* last_logged_opid = */ nullptr, itest::MustBeCommitted::kTrue));

  constexpr auto offline_ts_idx = 0;
  auto* offline_ts = cluster_->tablet_server(offline_ts_idx);
  offline_ts->Shutdown();
  LOG(INFO) << "Shutdown completed for tserver: " << offline_ts->uuid();
  const auto offline_ts_id = offline_ts->uuid();

  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    auto* ts = cluster_->tablet_server(ts_idx);
    if (ts->IsProcessAlive()) {
      ASSERT_OK(ts->FlushTablets({source_tablet_id}));
      ASSERT_OK(WaitForAnySstFiles(*ts, source_tablet_id));
    }
  }
  ASSERT_OK(SplitTablet(source_tablet_id));
  ASSERT_OK(WaitForTablets(3));

  ASSERT_OK(cluster_->AddTabletServer());
  const auto new_ts_id = cluster_->tablet_server(3)->uuid();
  LOG(INFO) << "Started new tserver: " << new_ts_id;

  ASSERT_OK(cluster_->WaitForTabletServerCount(4, 20s));
  LOG(INFO) << "New tserver has been added: " << new_ts_id;

  const auto deadline = CoarseMonoClock::Now() + 30s * kTimeMultiplier;
  std::set<TabletServerId> source_tablet_replicas;
  auto s = LoggedWait(
      [this, &deadline, &source_tablet_id, &offline_ts_id, &new_ts_id, &source_tablet_replicas] {
        const MonoDelta remaining_timeout = deadline - CoarseMonoClock::Now();
        if (remaining_timeout.IsNegative()) {
          return false;
        }
        master::TabletLocationsPB resp;
        const auto s = itest::GetTabletLocations(
            cluster_.get(), source_tablet_id, remaining_timeout, &resp);
        if (!s.ok()) {
          return false;
        }
        source_tablet_replicas.clear();
        for (auto& replica : resp.replicas()) {
          source_tablet_replicas.insert(replica.ts_info().permanent_uuid());
        }
        if (source_tablet_replicas.size() != kReplicationFactor) {
          return false;
        }
        if (source_tablet_replicas.count(offline_ts_id) > 0) {
          // We don't expect source tablet to have replica on offline tserver.
          return false;
        }
        return source_tablet_replicas.count(new_ts_id) > 0;
      },
      deadline,
      Format("Waiting for source tablet $0 to be moved to ts-4 ($1)", source_tablet_id, new_ts_id));

  ASSERT_TRUE(s.ok()) << s << ". Source tablet replicas: " << AsString(source_tablet_replicas);

  LOG(INFO) << "Waiting for parent + child tablets on all online tservers...";

  // Wait for the split to be completed on all online tservers.
  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    if (cluster_->tablet_server(ts_idx)->IsProcessAlive()) {
      ASSERT_OK(WaitForTablets(3, ts_idx));
    }
  }

  // Restarting offline_ts, because ClusterVerifier requires all tservers to be online.
  ASSERT_OK(offline_ts->Start());
  // Wait for tablet moves to be completed and have 1 parent + 2 child tablets with
  // kReplicationFactor replicas each.
  const auto expected_tablet_replicas = (1 + 2) * kReplicationFactor;
  std::vector<std::set<TabletId>> test_tablets_by_tserver;
  size_t num_test_tablet_replicas = 0;
  auto status = LoggedWaitFor(
      [&]() -> Result<bool> {
        test_tablets_by_tserver.clear();
        num_test_tablet_replicas = 0;
        for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
          auto tablets = VERIFY_RESULT(GetTestTableTabletIds(ts_idx));
          num_test_tablet_replicas += tablets.size();
          test_tablets_by_tserver.emplace_back(std::move(tablets));
        }
        return num_test_tablet_replicas == expected_tablet_replicas;
      },
      30s * kTimeMultiplier,
      Format(
          "Waiting for all tablet servers to have $0 total tablet replicas",
          expected_tablet_replicas));
  LOG(INFO) << "Test tablets replicas (" << num_test_tablet_replicas
            << "): " << AsString(test_tablets_by_tserver);
  ASSERT_OK(status);
}

// Make sure RBS of split parent and replay of SPLIT_OP don't delete child tablets data.
TEST_F(TabletSplitITest, ParentRemoteBootstrapAfterWritesToChildren) {
  constexpr auto kNumRows = kDefaultNumRows;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  // Disable leader moves.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_moves) = 0;

  auto source_tablet_id = ASSERT_RESULT(CreateSingleTabletAndSplit(kNumRows));

  LOG(INFO) << "Source tablet ID: " << source_tablet_id;

  // Write more rows into child tablets.
  ASSERT_OK(WriteRows(kNumRows, /* start_key = */ kNumRows + 1));
  ASSERT_OK(CheckRowsCount(kNumRows * 2));

  // Trigger and wait for RBS to complete on the followers of split parent tablet.
  for (auto& ts : cluster_->mini_tablet_servers()) {
    const auto* tablet_manager = ts->server()->tablet_manager();
    const auto peer = ASSERT_RESULT(tablet_manager->GetTablet(source_tablet_id));
    if (ASSERT_RESULT(peer->GetConsensus())->GetLeaderStatus() !=
        consensus::LeaderStatus::NOT_LEADER) {
      continue;
    }
    LOG(INFO) << Format(
        "Triggering RBS for tablet $0 peer $1", peer->tablet_id(), peer->permanent_uuid());
    peer->SetFailed(STATUS(InternalError, "Set to failed to initiate RBS for test"));

    ASSERT_OK(LoggedWaitFor(
        [&] { return peer->state() == tablet::RaftGroupStatePB::SHUTDOWN; }, 30s * kTimeMultiplier,
        Format(
            "Waiting for tablet $0 peer $1 shutdown", peer->tablet_id(), peer->permanent_uuid())));

    ASSERT_OK(LoggedWaitFor(
        [&] {
          const auto result = tablet_manager->GetTablet(source_tablet_id);
          if (!result.ok()) {
            return false;
          }
          if ((*result)->state() != tablet::RaftGroupStatePB::RUNNING) {
            return false;
          }
          const auto tablet = (*result)->shared_tablet_maybe_null();
          if (!tablet) {
            return false;
          }
          return tablet->metadata()->tablet_data_state() ==
                 tablet::TabletDataState::TABLET_DATA_SPLIT_COMPLETED;
        },
        30s * kTimeMultiplier,
        Format(
            "Waiting for tablet $0 peer $1 remote bootstrap completed", peer->tablet_id(),
            peer->permanent_uuid())));
  }

  // Make sure all child tablet replicas are not affected by split parent RBS that replayed
  // SPLIT_OP (should be idempotent).
  ASSERT_OK(CheckPostSplitTabletReplicasData(kNumRows * 2));

  // Write more data and make sure it is there.
  ASSERT_OK(WriteRows(kNumRows, /* start_key = */ kNumRows * 2 + 1));
  ASSERT_OK(CheckRowsCount(kNumRows * 3));
}

class TabletSplitSingleServerITestWithPartition :
    public TabletSplitSingleServerITest,
    public testing::WithParamInterface<Partitioning> {
};

TEST_P(TabletSplitSingleServerITestWithPartition, TestSplitEncodedKeyAfterBreakInTheMiddleOfSplit) {
  // Make catalog manager to do only Upsert in order to emulate master error/crash behaviour in the
  // middle of split. Restart is required to be sure the flags change is seen at the master's side.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_error_after_registering_split_tablets) = true;
  ASSERT_OK(cluster_->RestartSync());
  SetNumTablets(1);

  Schema schema;
  BuildSchema(GetParam(), &schema);
  ASSERT_OK(CreateTable(schema));

  ASSERT_RESULT(WriteRowsAndFlush(2000));
  auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  ASSERT_EQ(peers.size(), 1);
  ASSERT_OK(WaitForAnySstFiles(peers.front()));

  // Keep keys to compare later, and split
  const auto source_tablet_id =
      ASSERT_RESULT(GetSingleTestTabletInfo(ASSERT_RESULT(catalog_manager())))->id();
  const auto key_response = ASSERT_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));
  ASSERT_FALSE(ASSERT_RESULT(SendMasterRpcSyncSplitTablet(source_tablet_id)).has_error());

  // Split should return an OK status, so, let's try to wait for child tablets. The wait must fail
  // as master error has been simulated in the middle.
  auto split_factor = cluster_->GetSplitFactor();
  const auto status = WaitForTabletSplitCompletion(
      /* expected_non_split_tablets = */ split_factor,
      /* expected_split_tablets = */ 0,
      /* num_replicas_online = */ 0,
      client::kTableName,
      /* core_dump_on_failure = */ false);
  ASSERT_NOK(status) << "Corresponding split is expected to fail!";

  // Reset flag to emulate partitions re-calculation.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_error_after_registering_split_tablets) = false;
  ASSERT_OK(cluster_->RestartSync());

  // Split should pass without any error.
  const auto response = ASSERT_RESULT(SendMasterRpcSyncSplitTablet(source_tablet_id));
  ASSERT_FALSE(response.has_error()) << response.error().ShortDebugString();
  ASSERT_OK(WaitForTabletSplitCompletion(split_factor /* expected_non_split_tablets */));

  // For each child tablet, lookup its position in the sub-partition sequence, and verify the
  // partition and key bounds are as expected.
  const auto& split_partition_keys = key_response.split_partition_keys();
  const auto& split_encoded_keys = key_response.split_encoded_keys();
  ASSERT_EQ(split_partition_keys.size(), split_factor - 1);
  ASSERT_EQ(split_encoded_keys.size(), split_factor - 1);
  peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id());
  ASSERT_EQ(peers.size(), split_factor);
  const auto first_child_idx = 0;
  const auto last_child_idx = split_factor - 1;
  for (const auto& peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    const auto& key_bounds = tablet->key_bounds();
    ASSERT_TRUE(key_bounds.IsInitialized());

    const auto& partition_end = peer->tablet_metadata()->partition()->partition_key_end();
    const auto& partition_start = peer->tablet_metadata()->partition()->partition_key_start();
    const auto lower_key_bound = key_bounds.lower.ToStringBuffer();
    const auto upper_key_bound = key_bounds.upper.ToStringBuffer();

    int child_idx;
    if (partition_end.empty()) {
      // Last child.
      child_idx = last_child_idx;
    } else {
      // Other children.
      const auto it = std::lower_bound(
          split_partition_keys.begin(), split_partition_keys.end(), partition_end);
      child_idx = narrow_cast<int>(std::distance(split_partition_keys.begin(), it));
      CHECK_LT(child_idx, last_child_idx);
    }

    const auto& expected_partition_start =
        child_idx == first_child_idx ? std::string() : split_partition_keys[child_idx - 1];
    const auto& expected_lower_key_bound =
        child_idx == first_child_idx ? std::string() : split_encoded_keys[child_idx - 1];
    const auto& expected_partition_end =
        child_idx == last_child_idx ? std::string() : split_partition_keys[child_idx];
    const auto& expected_upper_key_bound =
        child_idx == last_child_idx ? std::string() : split_encoded_keys[child_idx];

    ASSERT_EQ(partition_start, expected_partition_start) << Format(
        "peer $0 partition start: $1, expected: $2",
        child_idx, FormatBytesAsStr(partition_start), FormatBytesAsStr(expected_partition_start));
    ASSERT_EQ(partition_end, expected_partition_end) << Format(
        "peer $0 partition end: $1, expected: $2",
        child_idx, FormatBytesAsStr(partition_end), FormatBytesAsStr(expected_partition_end));
    ASSERT_EQ(lower_key_bound, expected_lower_key_bound) << Format(
        "peer $0 lower key bound: $1, expected: $2",
        child_idx, FormatBytesAsStr(lower_key_bound), FormatBytesAsStr(expected_lower_key_bound));
    ASSERT_EQ(upper_key_bound, expected_upper_key_bound) << Format(
        "peer $0 upper key bound: $1, expected: $2",
        child_idx, FormatBytesAsStr(upper_key_bound), FormatBytesAsStr(expected_upper_key_bound));
  }
}

class TabletSplitSystemRecordsITest :
    public TabletSplitSingleServerITest,
    public testing::WithParamInterface<Partitioning> {
 protected:
  void SetUp() override {
    TabletSplitSingleServerITest::SetUp();
    SetNumTablets(1);

    // Disable automatic tablet splitting.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    // Disable automatic compactions.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) =
        std::numeric_limits<int32>::max();
  }

  Status VerifySplitKeyError(yb::tablet::TabletPtr tablet) {
    SCHECK_NOTNULL(tablet.get());

    // Get middle key directly from in-memory tablet and check correct message has been returned.
    const auto middle_key = tablet->GetSplitKeys(cluster_->GetSplitFactor());
    SCHECK_EQ(middle_key.ok(), false, IllegalState, "Valid split key is not expected.");
    const auto key_message = middle_key.status().message();
    const auto is_expected_key_message =
        strnstr(key_message.cdata(), "got internal record", key_message.size()) != nullptr;
    SCHECK_EQ(is_expected_key_message, true, IllegalState,
              Format("Unexpected error message: $0", middle_key.status().ToString()));
    LOG(INFO) << "System record middle key result: " << middle_key.status().ToString();

    // Test that tablet GetSplitKey RPC returns the same message.
    auto response = VERIFY_RESULT(SendTServerRpcSyncGetSplitKey(tablet->tablet_id()));
    SCHECK_EQ(response.has_error(), true, IllegalState,
              "GetSplitKey RPC unexpectedly succeeded.");
    const Status op_status = StatusFromPB(response.error().status());
    SCHECK_EQ(op_status.ToString(), middle_key.status().ToString(), IllegalState,
              Format("Unexpected error message: $0", op_status.ToString()));
    LOG(INFO) << "System record get split key result: " << op_status.ToString();

    return Status::OK();
  }
};

TEST_P(TabletSplitSystemRecordsITest, GetSplitKey) {
  // The idea of the test is to generate data with kNumTxns ApplyTransactionState records following
  // by 2 * kNumRows user records (very small number). This can be achieved by the following steps:
  //   1) pause ApplyIntentsTasks to keep ApplyTransactionState records
  //   2) run kNumTxns transaction with the same keys
  //   3) run manual compaction to collapse all user records to the latest transaction content
  //   4) at this step there are kNumTxns internal records followed by 2 * kNumRows user records

  // Disable the fix to split only across user keys.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_use_middle_user_key) = false;

  // Selecting a small period for history cutoff to force compacting records with the same keys.
  constexpr auto kHistoryRetentionSec = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec)
      = kHistoryRetentionSec;

  // The flag shouldn't be less than 2, setting it to 1 may cause RemoveIntentsTask to become stuck.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 2;

  // Force intents to not apply in ApplyIntentsTask.
  // Note: transactions are still partly applied via tablet::UpdateTxnOperation::DoReplicated(),
  // but ApplyTransactionState will not be removed from SST during compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 1;

  // This combination of txns number and user rows is enough to generate suitable number of
  // internal records to make middle key point to one of the ApplyTransactionState records.
  // Also this will prevent spawning logs with long operation timeout warnings.
  constexpr auto kNumTxns = 100;
  constexpr auto kNumRows = 3;

  Schema schema;
  BuildSchema(GetParam(), &schema);
  ASSERT_OK(CreateTable(schema));
  auto peer = ASSERT_RESULT(GetSingleTabletLeaderPeer());
  auto tablet = peer->shared_tablet_maybe_null();
  auto partition_schema = tablet->metadata()->partition_schema();
  LOG(INFO) << "System records partitioning: "
            << "hash = "  << partition_schema->IsHashPartitioning() << ", "
            << "range = " << partition_schema->IsRangePartitioning();

  for (auto i = 0; i < kNumTxns; ++i) {
    ASSERT_OK(WriteRows(&table_, kNumRows, 1, kNumRows * i));
  }

  // Sleep for kHistoryRetentionSec + delta to make sure all the records with the same keys
  // will be compacted. Taking into account FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms
  // is set, this leads to a warning for too long ScopedRWOperation (see ProcessApply routine).
  std::this_thread::sleep_for(std::chrono::seconds(kHistoryRetentionSec + 1));

  // Force manual compaction
  ASSERT_OK(FlushTestTable());
  ASSERT_OK(tablet->ForceManualRocksDBCompact());
  ASSERT_OK(LoggedWaitFor(
      [peer]() -> Result<bool> {
        return peer->tablet_metadata()->rocksdb_parent_data_compacted();
      },
      15s * kTimeMultiplier,
      "Wait for tablet manual compaction to be completed for peer: " + peer->tablet_id()));

  ASSERT_OK(VerifySplitKeyError(tablet));
}

// Verifies the tablet splitting scenario where SPLIT_OP is applied on some replica while the parent
// tablet's leader changes.
TEST_F_EX(TabletSplitITest, SplitOpApplyAfterLeaderChange, TabletSplitExternalMiniClusterITest) {
  constexpr auto kNumRows = kDefaultNumRows;

  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));

  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(kNumRows));
  const auto source_tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  LOG(INFO) << "Source tablet ID: " << source_tablet_id;

  // Select tserver to pause making sure it is not leader for source tablet (just for master to not
  // wait for re-election and GetSplitKey timeout before proceeding with the split).
  const auto paused_ts_idx =
      (ASSERT_RESULT(cluster_->GetTabletLeaderIndex(source_tablet_id)) + 1) %
      cluster_->num_tablet_servers();
  auto* paused_ts = cluster_->tablet_server(paused_ts_idx);

  // Disable failure detection before the split so child tablet detectors are never armed.
  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    ASSERT_OK(cluster_->SetFlag(
        cluster_->tablet_server(ts_idx), "enable_leader_failure_detection", "false"));
  }

  const auto paused_ts_id = paused_ts->uuid();
  LOG(INFO) << Format("Pausing ts-$0: $1", paused_ts_idx + 1, paused_ts_id);
  ASSERT_OK(paused_ts->Pause());

  ASSERT_OK(SplitTablet(source_tablet_id));
  // Wait for split to compete on all non-paused replicas.
  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    if (ts_idx != paused_ts_idx) {
      ASSERT_OK(WaitForTablets(3, ts_idx));
    }
  }

  // Make sure all test tablets have leaders.
  const auto tablet_ids = ASSERT_RESULT(GetTestTableTabletIds());
  for (auto& tablet_id : tablet_ids) {
    itest::TServerDetails* leader;
    ASSERT_OK(FindTabletLeader(ts_map, tablet_id, kRpcTimeout, &leader));
  }

  struct TabletLeaderInfo {
    PeerId peer_id;
    int64_t term;
  };

  auto get_leader_info = [&](const TabletId& tablet_id) -> Result<TabletLeaderInfo> {
    const auto leader_idx = VERIFY_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
    const auto leader_peer_id = cluster_->tablet_server(leader_idx)->uuid();
    LOG(INFO) << "Tablet " << tablet_id << " leader: " << leader_peer_id << " idx: " << leader_idx;
    consensus::ConsensusStatePB cstate;
    RETURN_NOT_OK(itest::GetConsensusState(
        ts_map[leader_peer_id].get(), tablet_id, consensus::CONSENSUS_CONFIG_ACTIVE, kRpcTimeout,
        &cstate));
    LOG(INFO) << "Tablet " << tablet_id << " cstate: " << cstate.DebugString();
    return TabletLeaderInfo {
        .peer_id = leader_peer_id,
        .term = cstate.current_term(),
    };
  };

  std::unordered_map<TabletId, TabletLeaderInfo> leader_info;
  int64_t max_leader_term = 0;
  for (auto& tablet_id : tablet_ids) {
    auto info = ASSERT_RESULT(get_leader_info(tablet_id));
    max_leader_term = std::max(max_leader_term, info.term);
    leader_info[tablet_id] = info;
  }
  LOG(INFO) << "Max leader term: " << max_leader_term;

  // A live (non-paused) source replica to drive an election from when the tablet is leaderless.
  auto* live_source_replica =
      ts_map[cluster_->tablet_server((paused_ts_idx + 1) % cluster_->num_tablet_servers())->uuid()]
          .get();

  // Make source tablet to advance term to larger than max_leader_term, so resumed replica will
  // apply split in later term than child leader replicas have.
  while (leader_info[source_tablet_id].term <= max_leader_term) {
    const auto source_leader_term = leader_info[source_tablet_id].term;
    // A stepdown-triggered election can be dropped when the cluster is loaded, so keep driving the
    // term forward (throttled ~1s) until it actually advances instead of failing after one attempt.
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          auto result = get_leader_info(source_tablet_id);
          if (result.ok()) {
            leader_info[source_tablet_id] = *result;
            if (result->term > source_leader_term) {
              return true;
            }
            // Leader exists but term has not advanced yet: step it down to force a new term.
            WARN_NOT_OK(
                itest::LeaderStepDown(
                    ts_map[result->peer_id].get(), source_tablet_id, nullptr, kRpcTimeout),
                "LeaderStepDown failed");
          } else {
            // No leader (a stepdown election was dropped); with failure detection off nothing
            // re-elects on its own, so force an election on a live replica.
            WARN_NOT_OK(
                itest::StartElection(live_source_replica, source_tablet_id, kRpcTimeout),
                "StartElection failed");
          }
          return false;
        },
        60s * kTimeMultiplier,
        Format("Waiting for term >$0 on source tablet ...", source_leader_term),
        /* initial_delay = */ 1s, /* delay_multiplier = */ 1.0));
  }

  ASSERT_OK(paused_ts->Resume());

  // Wait for all replicas to have only 2 child tablets (parent tablet will be deleted).
  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    ASSERT_OK(WaitForTablets(2, ts_idx));
  }

  ASSERT_OK(cluster_->WaitForTabletsRunning(paused_ts, 20s * kTimeMultiplier));

  // Make sure resumed replicas are not ahead of leader.
  const auto child_tablet_ids = ASSERT_RESULT(GetTestTableTabletIds());
  for (auto& child_tablet_id : child_tablet_ids) {
    consensus::ConsensusStatePB cstate;
    ASSERT_OK(itest::GetConsensusState(
        ts_map[paused_ts_id].get(), child_tablet_id, consensus::CONSENSUS_CONFIG_ACTIVE,
        kRpcTimeout, &cstate));
    LOG(INFO) << "Child tablet " << child_tablet_id
              << " resumed replica cstate: " << cstate.DebugString();

    ASSERT_LE(cstate.current_term(), leader_info[child_tablet_id].term);
  }
}

class TabletSplitSingleBlockITest :
    public TabletSplitSingleServerITest,
    public testing::WithParamInterface<Partitioning> {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 2_KB;
    TabletSplitSingleServerITest::SetUp();
    SetNumTablets(1);
  }

  Status DoSplitSingleBlock(
      const Partitioning partitioning, const uint32_t num_rows,
      std::function<Status(yb::tablet::Tablet* tablet)> rows_written_callback) {
    // Setup table with rows.
    Schema schema;
    BuildSchema(partitioning, &schema);
    RETURN_NOT_OK(CreateTable(schema));

    const auto source_tablet_id =
        VERIFY_RESULT(GetSingleTestTabletInfo(VERIFY_RESULT(catalog_manager())))->id();

    // Check empty case.
    LOG(INFO) << "Sending GetSplitKey Rpc";
    auto key_resp = VERIFY_RESULT(SendTServerRpcSyncGetSplitKey(source_tablet_id));
    SCHECK(key_resp.has_error(), IllegalState, "Error is expected");

    // Write a few records.
    RETURN_NOT_OK(WriteRows(num_rows));
    auto tablet_peer = VERIFY_RESULT(GetSingleTabletLeaderPeer());
    auto tablet = VERIFY_RESULT(tablet_peer->shared_tablet());
    RETURN_NOT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));

    // Wait for SST files appear on disc
    RETURN_NOT_OK(WaitFor(
        [&] { return tablet->regular_db()->GetCurrentVersionNumSSTFiles() > 0; },
        5s * kTimeMultiplier, "Waiting for successful write", MonoDelta::FromSeconds(1)));
    RETURN_NOT_OK(rows_written_callback(tablet.get()));

    // Send RPC for tablet splitting and validate response.
    LOG(INFO) << "Sending sync SPLIT Rpc";
    auto resp = VERIFY_RESULT(SendMasterRpcSyncSplitTablet(source_tablet_id));
    SCHECK(!resp.has_error(), IllegalState, resp.error().DebugString());

    RETURN_NOT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2));
    return CheckPostSplitTabletReplicasData(num_rows);
  }

  static Result<uint32_t> GetFirstDataBlockRestartPointsNumber(rocksdb::DB* regular_db) {
    SCHECK_NOTNULL(regular_db);

    auto table_reader = dynamic_cast<rocksdb::BlockBasedTable*>(
        VERIFY_RESULT(regular_db->TEST_GetLargestSstTableReader()));
    SCHECK_NOTNULL(table_reader);

    auto index_reader_base = VERIFY_RESULT(table_reader->TEST_GetIndexReader());
    auto index_reader = dynamic_cast<rocksdb::MultiLevelIndexReader*>(index_reader_base.get());
    SCHECK_NOTNULL(index_reader);

    // Due to test intention this method is supported only for multi-index with 1 level.
    if (index_reader->TEST_GetNumLevels() > 1) {
      return STATUS(NotSupported, "It is expected to have only one level for the index.");
    }

    std::unique_ptr<rocksdb::InternalIterator> index_iter(
        table_reader->NewIndexIterator(rocksdb::ReadOptions::kDefault));
    index_iter->SeekToFirst();
    RETURN_NOT_OK(index_iter->status());
    if (!VERIFY_RESULT(index_iter->CheckedValid())) {
      return STATUS(Incomplete, "Empty or too small SST.");
    }

    return table_reader->TEST_GetBlockNumRestarts(
        rocksdb::ReadOptions::kDefault, index_iter->value(), rocksdb::BlockType::kData);
  }
};

TEST_P(TabletSplitSingleBlockITest, SplitSingleDataBlockTablet) {
  ASSERT_OK(
      DoSplitSingleBlock(GetParam(), /* num_rows = */ 18, [](yb::tablet::Tablet* tablet) -> Status {
        const auto num_restarts =
            VERIFY_RESULT(GetFirstDataBlockRestartPointsNumber(tablet->regular_db()));
        if (num_restarts <= 1) {
          return STATUS(
              IllegalState,
              "RocksDB records structure might be changed, "
              "try to adjust rows number to have more than one restart point.");
        }
        return Status::OK();
      }));
}

TEST_P(TabletSplitSingleBlockITest, SplitSingleDataBlockOneRestartTablet) {
  ASSERT_OK(
      DoSplitSingleBlock(GetParam(), /* num_rows = */ 6, [](yb::tablet::Tablet* tablet) -> Status {
        const auto num_restarts =
            VERIFY_RESULT(GetFirstDataBlockRestartPointsNumber(tablet->regular_db()));
        if (num_restarts > 1) {
          return STATUS(
              IllegalState,
              "RocksDB records structure might be changed, "
              "try to adjust rows number to have exactly one restart point.");
        }
        return Status::OK();
      }));
}

TEST_P(TabletSplitSingleBlockITest, SplitSingleDataBlockMultiLevelTablet) {
  docdb::DisableYcqlPackedRow();
  // Required to simulate a case with num levels > 1 and top block restarts num == 1.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_index_block_restart_interval) = 4;

  ASSERT_OK(DoSplitSingleBlock(
      GetParam(), /* num_rows = */ 4000, [](yb::tablet::Tablet* tablet) -> Status {
        auto table_reader = dynamic_cast<rocksdb::BlockBasedTable*>(
            VERIFY_RESULT(tablet->regular_db()->TEST_GetLargestSstTableReader()));
        SCHECK_NOTNULL(table_reader);

        auto index_reader_base = VERIFY_RESULT(table_reader->TEST_GetIndexReader());
        auto index_reader = dynamic_cast<rocksdb::MultiLevelIndexReader*>(index_reader_base.get());
        SCHECK_NOTNULL(index_reader);

        if ((index_reader->TEST_GetNumLevels() == 1) ||
            (index_reader->TEST_GetTopLevelBlockNumRestarts() > 1)) {
          return STATUS(
              IllegalState,
              Format(
                  "Num level = $0, num top level restarts = $1. RocksDB records structure "
                  "might be changed, try to adjust rows number to have num levels > 1 "
                  "and num top level restarts == 1 for a top level index block.",
                  index_reader->TEST_GetNumLevels(),
                  index_reader->TEST_GetTopLevelBlockNumRestarts()));
        }
        return Status::OK();
      }));
}

namespace {

PB_ENUM_FORMATTERS(IsolationLevel);

template <typename T>
std::string TestParamToString(const testing::TestParamInfo<T>& param_info) {
  return ToString(param_info.param);
}

} // namespace

INSTANTIATE_TEST_CASE_P(
    TabletSplitITest,
    TabletSplitITestWithIsolationLevel,
    ::testing::ValuesIn(GetAllPbEnumValues<IsolationLevel>()),
    TestParamToString<IsolationLevel>);

INSTANTIATE_TEST_CASE_P(
    TabletSplitSingleServerITest,
    TabletSplitSingleServerITestWithPartition,
    ::testing::ValuesIn(kPartitioningArray),
    TestParamToString<Partitioning>);

INSTANTIATE_TEST_CASE_P(
    TabletSplitSingleServerITest,
    TabletSplitSystemRecordsITest,
    ::testing::ValuesIn(kPartitioningArray),
    TestParamToString<Partitioning>);

INSTANTIATE_TEST_CASE_P(
    TabletSplitSingleServerITest,
    TabletSplitSingleBlockITest,
    ::testing::ValuesIn(kPartitioningArray),
    TestParamToString<Partitioning>);

INSTANTIATE_TEST_CASE_P(
    TabletSplitExternalMiniClusterITest,
    TabletSplitExternalMiniClusterCrashITest,
    ::testing::Values(
        "TEST_crash_before_apply_tablet_split_op",
        "TEST_crash_before_source_tablet_mark_split_done",
        "TEST_crash_after_tablet_split_completed"));

INSTANTIATE_TEST_CASE_P(
    TabletSplitSingleServerITest,
    TabletNSplitSingleServerITest,
    ::testing::Values(2, 3, 4, 5));

namespace {

constexpr auto kMaxAcceptableFollowerLagMs = 2000;

Status CheckFollowerLag(
    ExternalMiniCluster& cluster, const itest::TabletServerMap& ts_map, const TabletId& tablet_id,
    const std::string& prefix) {
  constexpr auto kRpcTimeout = 60s * kTimeMultiplier;
  LOG(INFO) << prefix << " " << tablet_id << ":";
  for (auto& tserver : cluster.tserver_daemons()) {
    const auto tserver_id = tserver->uuid();

    consensus::ConsensusStatePB cstate;
    auto status = itest::GetConsensusState(
        ts_map.find(tserver_id)->second.get(), tablet_id, consensus::CONSENSUS_CONFIG_COMMITTED,
        kRpcTimeout, &cstate);

    const auto tablet_peer_str = Format("$0 T $1 P $2", prefix, tablet_id, tserver_id);
    if (status.ok()) {
      LOG(INFO) << "Committed config for " << tablet_peer_str << " has "
                << cstate.config().peers().size()
                << " peers: " << cstate.config().ShortDebugString();

      auto peer_health_result = cluster.GetTabletPeerHealth(*tserver, {tablet_id});
      if (peer_health_result.ok()) {
        SCHECK_EQ(peer_health_result->tablet_healths_size(), 1, InternalError, "");
        const auto follower_lag_ms = peer_health_result->tablet_healths(0).follower_lag_ms();
        LOG(INFO) << "Follower lag for " << tablet_peer_str << ": " << follower_lag_ms;
        SCHECK_LT(follower_lag_ms, kMaxAcceptableFollowerLagMs, InternalError, "");
      } else if (peer_health_result.status().IsIllegalState()) {
        LOG(INFO) << "Not getting follower lag for " << tablet_peer_str << " due to "
                  << peer_health_result.status();
      } else {
        LOG(INFO) << "Error getting follower lag for " << tablet_peer_str << ": " << status;
        return peer_health_result.status();
      }
    } else if (status.IsNotFound()) {
      LOG(INFO) << "Raft consensus for " << tablet_peer_str << " is not found";
    } else if (status.IsIllegalState()) {
      LOG(INFO) << "No raft consensus for " << tablet_peer_str << ": " << status;
    } else {
      LOG(INFO) << "Error getting Raft consensus for " << tablet_peer_str << ": " << status;
      return status;
    }
  }
  return Status::OK();
}

// AddServer RPC only returns when CONFIG_CHANGE_OP is majority replicated, so we do it async to
// avoid deadlock inside test.
class AddServerForTabletAsyncHelper {
 public:
  AddServerForTabletAsyncHelper(
      const TabletId& tablet_id, const itest::TServerDetails& leader,
      const itest::TServerDetails& replica_to_add, const MonoDelta& timeout) {
    thread_holder_.AddThreadFunctor(
        [leader = &leader, tablet_id, replica_to_add = &replica_to_add, timeout, this] {
          auto status = itest::AddServer(
              leader, tablet_id, replica_to_add, consensus::PeerMemberType::PRE_VOTER,
              std::nullopt, timeout);
          ERROR_NOT_OK(status, "AddServer error: ");
          status_ = status;
        });
  }

  Status Wait() {
    thread_holder_.JoinAll();
    auto status = status_;
    status_ = Status::OK();
    return status;
  }

  ~AddServerForTabletAsyncHelper() { CHECK_OK(Wait()); }

 private:
  Status status_;
  TestThreadHolder thread_holder_;
};

Status WaitForRbsCompletionAndCheckFollowerLag(
    ExternalMiniCluster& cluster, const itest::TabletServerMap& ts_map,
    const TabletId& parent_tablet_id, const client::YBTableInfo& table,
    ExternalTabletServer& added_tserver, const MonoDelta& timeout) {
  RETURN_NOT_OK(cluster.SetFlag(&added_tserver, "TEST_pause_rbs_before_download_wal", "false"));
  RETURN_NOT_OK(WaitUntilTabletRunning(
      ts_map.find(added_tserver.uuid())->second.get(), parent_tablet_id, timeout));
  LOG(INFO) << "Parent tablet peer on added tserver has completed bootstrap";

  RETURN_NOT_OK(CheckFollowerLag(cluster, ts_map, parent_tablet_id, "Parent tablet"));

  {
    const auto tablets_resp = VERIFY_RESULT(cluster.ListTablets(&added_tserver));
    for (const auto& status_and_schema : tablets_resp.status_and_schema()) {
      const auto& tablet_status = status_and_schema.tablet_status();
      const auto& tablet_id = tablet_status.tablet_id();
      if (tablet_status.table_id() != table.table_id) {
        continue;
      }
      if (tablet_id == parent_tablet_id) {
        continue;
      }
      return STATUS_FORMAT(
          InternalError, "We don't expect child tablets at added tserver but got: $0", tablet_id);
    }
  }

  SleepFor((kMaxAcceptableFollowerLagMs + 100) * 1ms);

  master::GetTableLocationsResponsePB resp;
  RETURN_NOT_OK(itest::GetTableLocations(
      &cluster, table.table_name, timeout, RequireTabletsRunning::kFalse, &resp));

  for (const auto& tablet_loc : resp.tablet_locations()) {
    const auto& tablet_id = tablet_loc.tablet_id();
    RETURN_NOT_OK(CheckFollowerLag(
        cluster, ts_map, tablet_id,
        std::string(tablet_id == parent_tablet_id ? "Parent" : "Child") + " tablet"));
  }
  return Status::OK();
}

} // namespace

TEST_F_EX(TabletSplitITest, SplitWithParentTabletMove, TabletSplitExternalMiniClusterITest) {
  constexpr auto kTimeout = 15s * kTimeMultiplier;
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_deleting_split_tablets", "true"));

  CreateSingleTablet();
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(4, kTimeout));
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  auto& added_tserver = *cluster_->tablet_server(3);
  const auto added_tserver_id = added_tserver.uuid();

  ASSERT_OK(WriteRowsAndFlush());
  const auto parent_tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  LOG(INFO) << "Parent tablet id: " << parent_tablet_id;

  // Delay committing operations on leader. We want SPLIT_OP to be added to Raft log but not
  // applied. And we can't block apply code path because it will hold ReplicaState mutex and block
  // Raft functioning for parent tablet, so we won't be able to reproduce the issue because RBS
  // won't be triggered. So instead we pause RaftConsensus::UpdateMajorityReplicated on parent
  // tablet leader that will pause both advancing committed op id and applying operations.
  const auto parent_leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(parent_tablet_id));
  auto* const parent_leader_tserver = cluster_->tablet_server(parent_leader_idx);
  const auto parent_leader_tserver_id = parent_leader_tserver->uuid();
  auto* const parent_leader_tserver_details = ts_map[parent_leader_tserver_id].get();
  ASSERT_OK(
      cluster_->SetFlag(parent_leader_tserver, "TEST_pause_update_majority_replicated", "true"));

  OpId last_logged_op_id;
  ASSERT_OK(itest::WaitForServerToBeQuiet(
      kTimeout, {parent_leader_tserver_details}, parent_tablet_id, &last_logged_op_id,
      itest::MustBeCommitted::kFalse));

  ASSERT_OK(SplitTablet(parent_tablet_id));

  // Wait for SPLIT_OP to be added to leader Raft log.
  ASSERT_OK(itest::WaitForServersToAgree(
      kTimeout, {parent_leader_tserver_details}, parent_tablet_id, last_logged_op_id.index + 1,
      /* actual_index = */ nullptr, itest::MustBeCommitted::kFalse));

  ASSERT_OK(cluster_->SetFlag(&added_tserver, "TEST_pause_rbs_before_download_wal", "true"));

  LOG(INFO) << "Adding server " << added_tserver_id << " for parent tablet " << parent_tablet_id;
  AddServerForTabletAsyncHelper add_server_helper(
      parent_tablet_id, *parent_leader_tserver_details, *ts_map[added_tserver_id], kTimeout);

  // Give some time for RBS to start and reach downloading WAL files. We can't wait for this event
  // explicitly because with the fix RBS won't happen.
  SleepFor(5s * kTimeMultiplier);

  // Unpause RaftConsensus::UpdateMajorityReplicated on parent tablet leader.
  ASSERT_OK(
      cluster_->SetFlag(parent_leader_tserver, "TEST_pause_update_majority_replicated", "false"));

  ASSERT_OK(add_server_helper.Wait());

  ASSERT_OK(WaitFor([&] -> Result<bool> {
    const auto parent_leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(parent_tablet_id));
    const auto parent_leader_tserver_id = cluster_->tablet_server(parent_leader_idx)->uuid();

    consensus::ConsensusStatePB cstate;
    auto status = itest::GetConsensusState(
        ts_map[parent_leader_tserver_id].get(), parent_tablet_id,
        consensus::CONSENSUS_CONFIG_COMMITTED, kRpcTimeout, &cstate);

    if (!status.ok()) {
      return false;
    }

    return cstate.config().peers_size() == 4;
  }, kTimeout, "Wait for parent tablet peer to have committed Raft config with 4 peers"));

  const auto table_info = ASSERT_RESULT(client_->GetYBTableInfo(client::kTableName));
  ASSERT_OK(WaitForRbsCompletionAndCheckFollowerLag(
      *cluster_, ts_map, parent_tablet_id, table_info, added_tserver, kTimeout));
}

class MultiZoneTabletSplitExternalMiniClusterITest : public TabletSplitExternalMiniClusterITest {
 public:
  void SetFlags() override {
    TabletSplitExternalMiniClusterITest::SetFlags();
    mini_cluster_opt_.extra_tserver_flags.push_back("--placement_zone=z${index}");
  }
};

TEST_F_EX(
    TabletSplitITest, SplitWithParentTabletRbsFromFollower,
    MultiZoneTabletSplitExternalMiniClusterITest) {
  constexpr auto kTimeout = 15s * kTimeMultiplier;
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_deleting_split_tablets", "true"));

  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  auto* ts3 = cluster_->tablet_server(2);

  CreateSingleTablet();
  const auto parent_tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  LOG(INFO) << "Parent tablet id: " << parent_tablet_id;

  // Make sure leader is ts-1 (in z0).
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  ASSERT_OK(
      itest::WaitForAllPeersToCatchup(parent_tablet_id, TServerDetailsVector(ts_map), kTimeout));
  {
    const auto parent_leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(parent_tablet_id));
    if (parent_leader_idx != 0) {
      ASSERT_OK(LeaderStepDown(
          ts_map[cluster_->tablet_server(parent_leader_idx)->uuid()].get(), parent_tablet_id,
          ts_map[ts1->uuid()].get(), kTimeout));
      ASSERT_OK(WaitUntilLeader(
          ts_map[ts1->uuid()].get(), parent_tablet_id, kTimeout,
          consensus::LeaderLeaseCheckMode::DONT_NEED_LEASE));
    }
  }

  ASSERT_OK(WriteRowsAndFlush());

  // We want SPLIT_OP to be added to Raft log but not yet applied on followers.
  for (auto* ts : {ts2, ts3}) {
    ASSERT_OK(cluster_->SetFlag(ts, "TEST_pause_apply_tablet_split", "true"));
  }

  {
    LogWaiter log_waiter({ts2, ts3}, "Pausing due to flag TEST_pause_apply_tablet_split");
    ASSERT_OK(SplitTablet(parent_tablet_id));
    ASSERT_OK(log_waiter.WaitFor(kTimeout));
  }

  ASSERT_OK(cluster_->AddTabletServer(true, {"--placement_zone=z2"}));
  ASSERT_OK(cluster_->WaitForTabletServerCount(4, kTimeout));
  auto& added_tserver = *cluster_->tablet_server(3);
  const auto added_tserver_id = added_tserver.uuid();
  ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));

  ASSERT_OK(cluster_->SetFlag(&added_tserver, "TEST_pause_rbs_before_download_wal", "true"));

  LOG(INFO) << "Adding server " << added_tserver_id << " for parent tablet " << parent_tablet_id;
  AddServerForTabletAsyncHelper add_server_helper(
      parent_tablet_id, *ts_map[ts1->uuid()], *ts_map[added_tserver_id], kTimeout);

  LogWaiter log_waiter(
      &added_tserver,
      parent_tablet_id + ": Pausing due to flag TEST_pause_rbs_before_download_wal");

  // Unpause applying SPLIT_OP on followers.
  for (auto* ts : {ts2, ts3}) {
    ASSERT_OK(cluster_->SetFlag(ts, "TEST_pause_apply_tablet_split", "false"));
  }

  ASSERT_OK(log_waiter.WaitFor(kTimeout));

  ASSERT_OK(add_server_helper.Wait());

  ASSERT_OK(WaitFor([&] -> Result<bool> {
    for (auto ts_idx = 0; ts_idx < 3; ++ts_idx) {
      const auto ts_uuid = cluster_->tablet_server(ts_idx)->uuid();

      consensus::ConsensusStatePB cstate;
      auto status = itest::GetConsensusState(
          ts_map[ts_uuid].get(), parent_tablet_id, consensus::CONSENSUS_CONFIG_COMMITTED,
          kRpcTimeout, &cstate);

      if (!status.ok()) {
        return false;
      }

      if (cstate.config().peers_size() != 4) {
        return false;
      }
    }
    return true;
  }, kTimeout, "Wait for parent tablet peers to have committed Raft config with 4 peers"));

  const auto table_info = ASSERT_RESULT(client_->GetYBTableInfo(client::kTableName));
  ASSERT_OK(WaitForRbsCompletionAndCheckFollowerLag(
      *cluster_, ts_map, parent_tablet_id, table_info, added_tserver, kTimeout));
}

// The master hints which replica of a split child tablet should start its first election, and
// only a running replica can get that hint. Here the tserver in the cluster's only preferred zone
// has not applied the split yet, so the children have no running replica in a preferred zone.
// They still get their leaders from the hint, on the tservers that have applied the split.
TEST_F_EX(
    TabletSplitITest, StartHintedElectionForChildTabletsWithLaggingPreferredReplica,
    MultiZoneTabletSplitExternalMiniClusterITest) {
  constexpr auto kTimeout = 15s * kTimeMultiplier;
  // With the load balancer off, the leader of the parent tablet stays out of the preferred zone.
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));

  CreateSingleTablet();
  const auto parent_tablet_id = ASSERT_RESULT(GetOnlyTestTabletId());
  ASSERT_OK(WriteRowsAndFlush());

  // The lagging tserver is a follower of the parent tablet, so the split does not depend on it.
  const auto parent_leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(parent_tablet_id));
  const auto lagging_ts_idx = (parent_leader_idx + 1) % cluster_->num_tablet_servers();
  auto* lagging_ts = cluster_->tablet_server(lagging_ts_idx);

  tools::ClusterAdminClient yb_admin_client(
      cluster_->GetMasterAddresses(), MonoDelta::FromSeconds(30));
  ASSERT_OK(yb_admin_client.Init());
  // A preferred zone has to be in the cluster placement, which is empty by default.
  ASSERT_OK(yb_admin_client.ModifyPlacementInfo(
      "cloud1.datacenter1.z0,cloud1.datacenter1.z1,cloud1.datacenter1.z2", 3,
      "" /* optional_uuid */));
  ASSERT_OK(yb_admin_client.SetPreferredZones({Format("cloud1.datacenter1.z$0", lagging_ts_idx)}));

  // From here on, a tablet without a leader can get one only from the master's hint.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_election_when_fail_detected", "true"));

  ASSERT_OK(cluster_->SetFlag(lagging_ts, "TEST_pause_apply_tablet_split", "true"));
  {
    LogWaiter log_waiter(lagging_ts, "Pausing due to flag TEST_pause_apply_tablet_split");
    ASSERT_OK(SplitTablet(parent_tablet_id));
    ASSERT_OK(log_waiter.WaitFor(kTimeout));
  }

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    size_t num_child_leaders = 0;
    for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
      if (ts_idx == lagging_ts_idx) {
        continue;
      }
      const auto tablets = VERIFY_RESULT(cluster_->GetTablets(cluster_->tablet_server(ts_idx)));
      for (const auto& tablet : tablets) {
        if (tablet.table_name() == table_->name().table_name() &&
            tablet.tablet_id() != parent_tablet_id && tablet.is_leader()) {
          ++num_child_leaders;
        }
      }
    }
    return num_child_leaders == 2;
  }, kTimeout, "Wait for both child tablets to have a leader"));

  ASSERT_OK(cluster_->SetFlag(lagging_ts, "TEST_pause_apply_tablet_split", "false"));
}

class TabletSplitITestMultiMaster : public TabletSplitITest {
 public:
  void SetUp() override {
    mini_cluster_opt_.num_masters = 3;
    TabletSplitITest::SetUp();
  }
};

// After a tablet split + alter table + master failover, the new master leader
// must NOT enter a retry loop sending AlterTable RPCs to the split parent tablet.
TEST_F(TabletSplitITestMultiMaster, AlterTableRetryLoopAfterSplitAndMasterFailover) {
  constexpr auto kNumRows = kDefaultNumRows;

  google::SetVLOGLevel("master_heartbeat_service", 1);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_unresponsive_ts_rpc_retry_limit) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_interval_ms) = 500;

  CreateSingleTablet();

  auto snapshot_util = std::make_unique<client::SnapshotTestUtil>();
  snapshot_util->SetProxy(&client_->proxy_cache());
  snapshot_util->SetCluster(cluster_.get());
  const auto schedule_id = ASSERT_RESULT(snapshot_util->CreateSchedule(
      table_, client::kTableName.namespace_type(), client::kTableName.namespace_name()));

  const auto split_hash_code = ASSERT_RESULT(WriteRowsAndGetMiddleHashCode(kNumRows));
  const TabletId parent_tablet_id = ASSERT_RESULT(SplitTabletAndValidate(
      split_hash_code, kNumRows, true));

  ASSERT_RESULT(snapshot_util->WaitScheduleSnapshot(schedule_id));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;
  auto* catalog_mgr = ASSERT_RESULT(catalog_manager());
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto parent = catalog_mgr->GetTabletInfo(parent_tablet_id);
    if (!parent.ok()) {
      return false;
    }
    return parent.get()->LockForRead()->is_hidden();
  }, 30s * kTimeMultiplier, "Wait for split parent to become hidden"));

  const auto table_name = table_.name();
  auto alterer = client_->NewTableAlterer(table_name);
  alterer->wait(true);
  TableProperties table_properties;
  table_properties.SetDefaultTimeToLive(300 * MonoTime::kMillisecondsPerSecond);
  alterer->SetTableProperties(table_properties);
  ASSERT_OK(alterer->Alter());

  StringWaiterLogSink skip_sink(
      "Skipping AlterTable for hidden already-split tablet " + parent_tablet_id);

  ASSERT_OK(cluster_->StepDownMasterLeader());

  ASSERT_OK(skip_sink.WaitFor(30s * kTimeMultiplier));

  SleepFor(5s * kTimeMultiplier);

  LOG(INFO) << "Skip count for split parent: " << skip_sink.GetEventCount();
}

// A new master leader must find a tablet that was large enough to split before the leader change.
TEST_F(TabletSplitITestMultiMaster, AutomaticSplitAfterMasterLeaderChange) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_validate_all_tablet_candidates) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_outstanding_tablet_split_limit_per_tserver) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_shard_count_per_node) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_split_low_phase_size_threshold_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  CreateSingleTablet();
  ASSERT_OK(WriteRowsAndFlush(1000));

  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;
  ASSERT_OK(WaitForTabletSplitCompletion(/* expected_non_split_tablets = */ 2));
}

}  // namespace yb
