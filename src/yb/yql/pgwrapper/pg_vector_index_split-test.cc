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

#include "yb/client/meta_cache.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table.h"

#include "yb/consensus/consensus.h"

#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/docdb_util.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/mini_master.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_vector_indexes.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"

#include "yb/vector_index/vector_lsm.h"
#include "yb/vector_index/vector_lsm_metadata.h"

#include "yb/yql/pgwrapper/pg_test_utils.h"
#include "yb/yql/pgwrapper/pg_vector_index_test_base.h"

DECLARE_bool(TEST_skip_deleting_split_tablets);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(TEST_stuck_add_tablet_to_table_task_enabled);
DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_int32(tasks_tracker_keep_time_multiplier);
DECLARE_bool(enable_table_owned_vector_reverse_mapping);
DECLARE_bool(enable_tablet_split_of_tables_with_vector_index);
DECLARE_bool(vector_index_require_parent_data_compacted_before_split);
DECLARE_bool(vector_index_store_payload);
DECLARE_int32(cleanup_split_tablets_interval_sec);
DECLARE_int32(TEST_sleep_after_vector_index_backfill_chunk_ms);
DECLARE_int64(db_block_size_bytes);
DECLARE_int64(tablet_force_split_threshold_bytes);
DECLARE_uint64(vector_index_initial_chunk_size);
DECLARE_string(TEST_stuck_add_table_to_tablet_id);

namespace yb::tablet {

extern bool TEST_skip_vector_index_post_split_compaction;
extern bool TEST_vector_index_force_parent_data_not_compacted;

} // namespace yb::tablet

namespace yb::pgwrapper {

////////////////////////////////////////////////////////
// PgDistributedVectorIndexTest
////////////////////////////////////////////////////////

using PgDistributedVectorIndexTestParam = std::tuple<VectorIndexEngine, PackingMode>;

template <>
struct TestParamTraits<PgDistributedVectorIndexTestParam> {
  using ParamType = PgDistributedVectorIndexTestParam;

  static bool IsColocated(const ParamType& param) {
    return false;
  }

  static VectorIndexEngine Engine(const ParamType& param) {
    return std::get<0>(param);
  }

  static PackingMode GetPackingMode(const ParamType& param) {
    return std::get<1>(param);
  }

  static auto TestParamGenerator() {
    return testing::Combine(
        testing::ValuesIn(kVectorIndexEngineArray),
        testing::ValuesIn(kPackingModeArray));
  }

  static auto TestParamNameGenerator() {
    return [](const testing::TestParamInfo<ParamType>& param_info) -> std::string {
      return ParamsToString(
          std::nullopt, Engine(param_info.param), GetPackingMode(param_info.param));
    };
  }
};

template <typename TestClass>
using PgDistributedVectorIndexTestParamsDecorator =
    PgVectorIndexTestParamsDecoratorBase<TestClass, PgDistributedVectorIndexTestParam>;

class PgDistributedVectorIndexTest
    : public PgDistributedVectorIndexTestParamsDecorator<PgVectorIndexTestBase> {
  using Base = PgDistributedVectorIndexTestParamsDecorator<PgVectorIndexTestBase>;

 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_split_tablets_interval_sec) =
        GetCleanupSplitTabletsIntervalSec();
    Base::SetUp();
  }

  virtual int GetCleanupSplitTabletsIntervalSec() const {
    return 1;
  }
};

MAKE_VECTOR_INDEX_PARAM_TEST_SUITE(PgDistributedVectorIndexTest);

// A dropped vector index retained by a snapshot schedule must survive a split of its indexed
// table's tablet followed by a master restart. The reloaded master maps the index onto the split
// children too, which are not retained, and removing it from them must keep the retained split
// parent. Otherwise the index is deleted and PITR to before the drop crashes the master.
TEST_P(PgDistributedVectorIndexTest, DroppedIndexRetainedAcrossSplitAndMasterRestart) {
  constexpr size_t kNumRows = 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  num_pre_split_tablets_ = 1;

  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());

  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, DbName(), client::WaitSnapshot::kTrue, 10min, 20min));

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  auto tablet_id = peers.front()->tablet_id();
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  auto vector_indexes = tablet->vector_indexes().List();
  ASSERT_EQ(vector_indexes->size(), 1);
  auto index_id = vector_indexes->front()->table_id();

  auto restore_at = cluster_->mini_master(0)->Now();
  ASSERT_OK(conn.Execute("DROP INDEX " + kVectorIndexName));

  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), tablet_id));
  ASSERT_OK(RestartMaster());

  auto index_tablets = [this, &index_id]() -> Result<master::TabletInfos> {
    auto& catalog_manager = VERIFY_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();
    auto index = catalog_manager.GetTableInfo(index_id);
    SCHECK_NOTNULL(index);
    SCHECK(!index->LockForRead()->is_deleted(), IllegalState, "Index table deleted");
    return index->GetTabletsIncludeInactive();
  };

  // Hidden table cleanup removes the index from the split children.
  ASSERT_OK(WaitFor(
      [&index_tablets, &tablet_id]() -> Result<bool> {
        return std::ranges::all_of(VERIFY_RESULT(index_tablets()), [&tablet_id](const auto& t) {
          return t->tablet_id() == tablet_id;
        });
      },
      30s * kTimeMultiplier, "Index removed from split children"));

  // The index stays on the retained split parent.
  auto tablets = ASSERT_RESULT(index_tablets());
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets.front()->tablet_id(), tablet_id);

  ASSERT_OK(snapshot_util.RestoreSnapshotSchedule(schedule_id, restore_at));

  conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(VerifyRead(conn, kNumRows, AddFilter::kFalse));
}

// A vector index dropped after a split of its indexed table's tablet still lists the split parent.
// The snapshot schedule releases the parent first, and the master deletes it and drops it from its
// maps. That must also drop it from the hidden index, so the index is cleaned up once the schedule
// releases it too. See issue #35111.
TEST_P(PgDistributedVectorIndexTest, DroppedIndexCleanedUpAfterSplitParentDeleted) {
  constexpr size_t kNumRows = 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  // The finished DeleteTablet tasks of the split parent hold its TabletInfo while they are kept by
  // the tasks tracker, which would hide the issue.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tasks_tracker_keep_time_multiplier) = 0;
  num_pre_split_tablets_ = 1;

  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());

  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  const auto retention = 30s * kTimeMultiplier;
  auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, DbName(), client::WaitSnapshot::kTrue, 1s * kTimeMultiplier,
      retention));

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  auto tablet_id = peers.front()->tablet_id();
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  auto table_id = tablet->metadata()->table_id();
  auto vector_indexes = tablet->vector_indexes().List();
  ASSERT_EQ(vector_indexes->size(), 1);
  auto index_id = vector_indexes->front()->table_id();
  tablet.reset();
  peers.clear();

  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), tablet_id));

  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  ASSERT_OK(WaitFor(
      [&catalog_manager, &tablet_id]() -> Result<bool> {
        return VERIFY_RESULT(catalog_manager.GetTabletInfo(tablet_id))->LockForRead()->is_hidden();
      },
      30s * kTimeMultiplier, "Split parent hidden"));
  // The schedule must release the split parent well before the index, so the parent is deleted and
  // dropped from the master's maps while the index still lists it.
  ASSERT_OK(snapshot_util.WaitScheduleSnapshot(
      schedule_id, cluster_->mini_master(0)->Now().AddDelta(5s * kTimeMultiplier)));

  ASSERT_OK(conn.Execute("DROP INDEX " + kVectorIndexName));

  ASSERT_OK(WaitFor(
      [&catalog_manager, &table_id, &tablet_id] {
        return std::ranges::any_of(
            catalog_manager.GetDeletedSplitParents(table_id),
            [&tablet_id](const auto& entry) { return entry.first == tablet_id; });
      },
      retention + 30s * kTimeMultiplier, "Split parent dropped from the master's maps"));
  auto index = catalog_manager.GetTableInfo(index_id);
  ASSERT_NE(index, nullptr);
  ASSERT_TRUE(index->LockForRead()->is_hidden_but_not_deleting());

  ASSERT_OK(WaitFor(
      [&index] { return index->LockForRead()->is_deleted(); },
      retention + 30s * kTimeMultiplier, "Dropped index deleted"));
}

// Use `BaseTable` test name prefix to identify the tests where indexable table split happens
// before the vector index creation.
TEST_P(PgDistributedVectorIndexTest, BaseTableManualSplitSimple) {
  constexpr size_t kNumRows = 20;

  // Small data blocks so compact rows (and any reverse-mapping records) span multiple blocks;
  // otherwise GetMiddleKey's single-block fallback can pick an internal key and split fails.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 0, kNumRows - 1, /* keep_vectors = */ true));

  // Wait for all intents are applied and flush tablets.
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  // Trigger tablet split.
  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), peers.front()->tablet_id()));

  // Create vector index.
  ASSERT_OK(CreateIndex(conn));

  // Select whole set of vectors and verify.
  auto query_vector = Vector(RandomUniformInt(0UL, kNumRows - 1));
  auto num_found = ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));

  // It's OK if searching for all vectors returns less number of vectors due to
  // algorithm's recall factor. We can tolerate 90% of recall.
  ASSERT_GE(static_cast<float>(num_found), kNumRows * 0.9);
  ASSERT_LE(num_found, kNumRows);

  // Make sure drop table works fine.
  ASSERT_OK(conn.Execute("DROP TABLE test"));
}

TEST_P(PgDistributedVectorIndexTest, ManualSplitSimple) {
  constexpr size_t kNumRows = 80;
  num_pre_split_tablets_ = 2;
  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, /* start_row = */ 0, kNumRows - 1, /* keep_vectors = */ true));

  // Wait for all intents are applied and flush tablets.
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  // Trigger tablet split for the second tablet.
  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 2);
  std::ranges::sort(peers, [](const auto& peer1, const auto& peer2) {
    const auto& part1 = peer1->tablet_metadata()->partition()->partition_key_start();
    const auto& part2 = peer2->tablet_metadata()->partition()->partition_key_start();
    return part1 < part2;
  });

  LOG(INFO) << "Splitting tablet " << peers.back()->tablet_id();
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
     cluster_.get(), peers.back()->tablet_id()));

  // Make sure parent tablet got cleaned up.
  SleepFor(MonoDelta::FromSeconds(
      2 * ANNOTATE_UNPROTECTED_READ(FLAGS_cleanup_split_tablets_interval_sec)));

  const auto unsplit_tablet = peers.front()->tablet_id();
  peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 3);

  // Verify tablet dirs exist.
  auto* env = Env::Default();
  for (const auto& peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    DCHECK_ONLY_NOTNULL(tablet.get());
    const auto* meta = tablet->metadata();
    ASSERT_TRUE(env->DirExists(meta->rocksdb_dir()));
    ASSERT_TRUE(env->DirExists(meta->intents_rocksdb_dir()));
    ASSERT_TRUE(env->DirExists(meta->snapshots_dir()));
    auto indexes = tablet->vector_indexes().List();
    ASSERT_TRUE(indexes);
    ASSERT_FALSE(indexes->empty());
    for (const auto& vi : *indexes) {
      const auto vi_dir = meta->vector_index_dir(vi->options());
      ASSERT_TRUE(env->DirExists(vi_dir));
      if (unsplit_tablet == tablet->tablet_id()) {
        const auto files = AsString(
            ASSERT_RESULT(vector_index::ListVectorLSMFiles(env, vi_dir)).manifest_and_chunk_files);
        const auto expected_files = Format(
            "[0.meta, vectorindex_1$0]",
            docdb::GetVectorIndexChunkFileExtension(vi->options()));
        ASSERT_STR_EQ(files, expected_files);
      } else {
        // Wait for compaction is done.
        // InitFrontiers flushes the frontier (creating manifest 1), then compaction
        // creates manifest 2 and the compacted chunk file.
        ASSERT_OK(
            LoggedWaitFor([vi]() -> Result<bool> {
              return vi->TEST_NextManifestFileNo() > 2;
            }, MonoDelta::FromSeconds(10),
            Format("Vector index compaction,tablet $0", tablet->tablet_id()))
        );
        const auto expected_files = Format(
            "[0.meta, 1.meta, 2.meta, vectorindex_2$0]",
            docdb::GetVectorIndexChunkFileExtension(vi->options()));
        // The compacted chunk file is removed in background, after the compaction is done.
        std::string files;
        auto status = LoggedWaitFor([env, &vi_dir, &expected_files, &files]() -> Result<bool> {
          files = AsString(VERIFY_RESULT(vector_index::ListVectorLSMFiles(env, vi_dir))
              .manifest_and_chunk_files);
          return files == expected_files;
        }, 10s * kTimeMultiplier, "Compacted chunk file removed");
        ASSERT_TRUE(status.ok())
            << status << ", files: " << files << ", expected: " << expected_files;
      }
    }
  }

  // Select whole set of vectors and verify.
  auto query_vector = Vector(RandomUniformInt(0UL, kNumRows - 1));
  auto num_found = ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));

  // It's OK if searching for all vectors returns less number of vectors due to
  // algorithm's recall factor. We can tolerate 90% of recall.
  ASSERT_GE(static_cast<float>(num_found), kNumRows * 0.9);
  ASSERT_LE(num_found, kNumRows);

  // TODO(vector_index): Verify compacted tablets content once GH29378 is fixed.
}

// GH#32321: a tablet split should be postponed until its vector index backfill has finished.
// During backfill the reverse mapping records are written into the tablet's regular RocksDB. That
// growth pushes the tablet past the split threshold, so without this enhancement the split starts
// while the backfill is still running.
TEST_P(PgDistributedVectorIndexTest, AutoSplitDuringBackfill) {
  constexpr size_t kNumRows = RegularBuildVsSanitizers(500, 200);

  // Split threshold is sized for backfill-written reverse mappings; table-owned skips that path.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_table_owned_vector_reverse_mapping) = false;

  // Allow splitting of a table that has a vector index; otherwise the split is rejected outright.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tablet_split_of_tables_with_vector_index) = true;

  // Do not split while the base table is being populated; the split should only be considered once
  // the vector index backfill starts writing reverse mapping records.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  // Keep the split parent, and keep its leader from being moved, so the backfill state of the
  // leader the master gates the split on can be checked once the split is seen.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  // Backfill the index in many small chunks and slow each chunk down, so the reverse mapping
  // records accumulate and the backfill stays in progress long enough for the master to trigger
  // the split.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_initial_chunk_size) = kNumRows / 20 + 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_after_vector_index_backfill_chunk_ms) =
      100 * kTimeMultiplier;

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, /* start_row = */ 0, kNumRows - 1, /* keep_vectors = */ true));

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  // Counts the distinct tablets of the "test" table. Grows above one once the tablet splits.
  auto num_tablets = [this]() -> Result<size_t> {
    auto peers = VERIFY_RESULT(
        ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kAll));
    std::unordered_set<TabletId> tablet_ids;
    for (const auto& peer : peers) {
      tablet_ids.insert(peer->tablet_id());
    }
    return tablet_ids.size();
  };

  // Pick a split threshold that the base table alone does not reach, but that the extra reverse
  // mapping records written during the backfill will.
  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  const auto parent_id = peers.front()->tablet_id();
  // The parent's leader in the highest term, and that term; a null peer when no replica leads.
  // Replicas without consensus (not ready or shutting down) are skipped.
  auto parent_leader = [this, &parent_id]() -> Result<std::pair<tablet::TabletPeerPtr, int64_t>> {
    std::pair<tablet::TabletPeerPtr, int64_t> result(nullptr, -1);
    for (const auto& peer : VERIFY_RESULT(ListTabletPeers(cluster_.get(), parent_id))) {
      auto peer_consensus = peer->GetConsensus();
      if (!peer_consensus.ok()) {
        continue;
      }
      auto state = (*peer_consensus)->ConsensusState(consensus::CONSENSUS_CONFIG_COMMITTED);
      if (state.leader_uuid() == peer->permanent_uuid() && state.current_term() > result.second) {
        result = {peer, state.current_term()};
      }
    }
    return result;
  };
  const auto base_size =
      ASSERT_RESULT(peers.front()->shared_tablet())->GetCurrentVersionSstFilesSize();
  LOG(INFO) << "Base table SST size: " << base_size;
  ASSERT_EQ(ASSERT_RESULT(num_tablets()), 1);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_force_split_threshold_bytes) = base_size + 1_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = true;

  std::atomic<bool> backfill_done{false};

  TestThreadHolder threads;
  // Keep flushing the regular RocksDB so the reverse mapping records written during backfill land
  // in SST files and get reported to the master while the backfill is still running.
  threads.AddThreadFunctor([this, &backfill_done] {
    while (!backfill_done.load(std::memory_order_acquire)) {
      ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));
      std::this_thread::sleep_for(100ms * kTimeMultiplier);
    }
  });
  // While the parent stays in this term, its leader is the replica the master consults.
  int64_t initial_term = -1;
  ASSERT_OK(WaitFor([&parent_leader, &initial_term]() -> Result<bool> {
    initial_term = VERIFY_RESULT(parent_leader()).second;
    return initial_term >= 0;
  }, 30s * kTimeMultiplier, "Parent tablet leader"));
  // Whether the replica has a vector index and no active backfill.
  auto backfill_done_on = [](const tablet::TabletPeerPtr& peer) {
    auto tablet = peer ? peer->shared_tablet_maybe_null() : nullptr;
    if (!tablet) {
      return false;
    }
    auto list = tablet->vector_indexes().List();
    return list && !list->empty() && !tablet->vector_indexes().HasActiveBackfill();
  };
  // Watch for the tablet split: the master must hold it off until the leader it consults reports
  // the backfill done. Backfill state only goes from active to done, so a replica still backfilling
  // once the split is visible was backfilling when the master decided. Followers may legitimately
  // still be backfilling.
  threads.AddThreadFunctor(
      [this, &parent_id, &parent_leader, backfill_done_on, &num_tablets, initial_term,
       &stop = threads.stop_flag()] {
    while (!stop.load(std::memory_order_acquire)) {
      if (ASSERT_RESULT(num_tablets()) <= 1) {
        std::this_thread::sleep_for(50ms * kTimeMultiplier);
        continue;
      }
      const auto leader = ASSERT_RESULT(parent_leader());
      if (leader.second == initial_term) {
        // One leader per term, so this replica led when the master decided.
        ASSERT_TRUE(backfill_done_on(leader.first))
            << "Tablet split started before the vector index backfill finished";
      } else {
        // The consulted leader is unknown, but it reported done, so some replica must be done.
        // Weaker: misses a split started while the consulted leader was still backfilling if
        // another replica had already finished.
        if (leader.second < 0) {
          LOG(WARNING) << "Parent tablet has no leader";
        } else {
          LOG(WARNING) << "Parent leader term changed from " << initial_term << " to "
                       << leader.second;
        }
        LOG(WARNING) << "Consulted leader unknown, only checking that some parent replica "
                     << "finished the backfill";
        bool any_done = false;
        for (const auto& peer : ASSERT_RESULT(ListTabletPeers(cluster_.get(), parent_id))) {
          any_done = any_done || backfill_done_on(peer);
        }
        ASSERT_TRUE(any_done) << "Tablet split started before any replica finished the backfill";
      }
      break;
    }
  });

  // Backfill the vector index. The reverse mapping growth pushes the tablet over the split
  // threshold.
  ASSERT_OK(CreateIndex(conn));
  backfill_done.store(true, std::memory_order_release);
  threads.Stop();

  // Consolidate the many small SST files produced by the periodic flushes above into a single SST,
  // so the tablet has a findable split key.
  ASSERT_OK(cluster_->CompactTablets());

  // The split should still happen once the backfill completes, confirming the tablet actually
  // exceeded the split threshold (i.e. the scenario was exercised, not just avoided).
  ASSERT_OK(WaitFor([&num_tablets]() -> Result<bool> {
    return VERIFY_RESULT(num_tablets()) > 1;
  }, 60s * kTimeMultiplier, "Tablet split after backfill"));

  // The index must still return all rows. TEST_vector_index_exact makes the search exact, so every
  // row must be found.
  auto query_vector = Vector(RandomUniformInt<size_t>(0, kNumRows - 1));
  auto num_found = ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));
  ASSERT_EQ(num_found, kNumRows);
}

TEST_P(PgDistributedVectorIndexTest, AnotherVectorIndexCreationAfterManualSplit) {
  constexpr size_t kNumRows = 80;

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 0, kNumRows - 1));

  const auto main_table_id = ASSERT_RESULT(GetTableIDFromTableName("test"));
  auto main_table = ASSERT_RESULT(client_->OpenTable(main_table_id));

  // Warm meta cache with pre-split layout.
  auto count = ASSERT_RESULT(conn.FetchAllAsString("SELECT COUNT(*) FROM test"));
  ASSERT_EQ(kNumRows, std::stoi(count));

  // Keep a stale base-table schema snapshot (without vector indexes) so that
  // RefreshTablePartitions(base) does not erase vector-index entries from MetaCache.
  ASSERT_TRUE(main_table->index_map().empty());

  ASSERT_OK(CreateIndex(conn));

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), peers.front()->tablet_id()));

  LOG(INFO) << "Creating another index";
  ASSERT_OK(CreateIndex(conn, "another"));

  ASSERT_OK(conn.Execute("DROP TABLE test"));
}

TEST_P(PgDistributedVectorIndexTest, MetaCacheBaseTableStaleLookupAfterSplit) {
  constexpr size_t kNumRows = 40;

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 0, kNumRows - 1, /* keep_vectors = */ true));

  const auto main_table_id = ASSERT_RESULT(GetTableIDFromTableName("test"));
  auto main_table = ASSERT_RESULT(client_->OpenTable(main_table_id));

  // Warm up cache with pre-split tablet layout.
  ASSERT_EQ(ASSERT_RESULT(LookupNumTablets(main_table)), 1);

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), peers.front()->tablet_id()));

  ASSERT_OK(CreateIndex(conn));

  const auto vector_table_id = ASSERT_RESULT(GetTableIDFromTableName(kVectorIndexName));
  auto vector_table = ASSERT_RESULT(client_->OpenTable(vector_table_id));

  // Vector index lookup should observe post-split partitions.
  ASSERT_GE(ASSERT_RESULT(LookupNumTabletsWithRetry(vector_table)), 2);

  // The expectation here is to have main table still see stale partition list, because
  // nothing was triggered for the main table since the split.
  ASSERT_EQ(1, ASSERT_RESULT(LookupNumTablets(main_table)));

  auto query_vector = Vector(RandomUniformInt(0UL, kNumRows - 1));
  auto num_found = ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));
  ASSERT_GE(static_cast<float>(num_found), kNumRows * 0.9);
  ASSERT_LE(num_found, kNumRows);

  ASSERT_OK(conn.Execute("DROP TABLE test"));
}

TEST_P(PgDistributedVectorIndexTest, MetaCacheLookupAfterDropWithoutReads) {
  constexpr size_t kNumRows = 20;

  // Small data blocks so compact rows (and any reverse-mapping records) span multiple blocks;
  // otherwise GetMiddleKey's single-block fallback can pick an internal key and split fails.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 0, kNumRows - 1, /* keep_vectors = */ true));

  // Warm up main table cache before split.
  const auto main_table_id = ASSERT_RESULT(GetTableIDFromTableName("test"));
  auto main_table = ASSERT_RESULT(client_->OpenTable(main_table_id));
  ASSERT_EQ(ASSERT_RESULT(LookupNumTablets(main_table)), 1);

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), peers.front()->tablet_id()));

  // Create vector index after the base table split and then drop the table
  // without running any vector query. The main table may still have stale
  // partition information in cache at this point.
  ASSERT_OK(CreateIndex(conn));
  ASSERT_OK(conn.Execute("DROP TABLE test"));
}

// After a network cut, other requests leave the tablet leaders marked as failed in the meta cache.
// The readiness poll should refresh tablet locations instead of polling until the timeout.
TEST_P(PgDistributedVectorIndexTest, CreateIndexWithFailedLeadersInMetaCache) {
  constexpr size_t kNumRows = 64;

  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));
  // So the test fails instead of hanging if CREATE INDEX never returns.
  ASSERT_OK(conn.ExecuteFormat(
      "SET statement_timeout = $0", ToMilliseconds(60s * kTimeMultiplier)));

  std::atomic<bool> poll_started{false};
  std::atomic<size_t> num_marked_failed{0};
  auto* sync_point = yb::SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "PgClientService::PollVectorIndexReady:TabletsLookedUp",
      [&poll_started, &num_marked_failed](void* arg) {
        if (poll_started.exchange(true)) {
          return;
        }
        auto& tablets = *static_cast<std::vector<client::internal::RemoteTabletPtr>*>(arg);
        for (const auto& tablet : tablets) {
          auto* leader = tablet->LeaderTServer();
          if (leader &&
              tablet->MarkReplicaFailed(leader, STATUS(NetworkError, "Simulated network cut"))) {
            ++num_marked_failed;
          }
        }
      });
  sync_point->EnableProcessing();
  auto sync_point_cleanup = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ASSERT_OK(CreateIndex(conn));
  ASSERT_GT(num_marked_failed.load(), 0);
}

// The test verifies that a split is blocked if parent tablet has uncompacted vector indexes data.
TEST_P(PgDistributedVectorIndexTest, SplitBlockedWithOrphanedPostSplitData) {
  constexpr size_t kNumRows = 80;

  // The knobs below are process-wide, restore them to not affect the following tests.
  auto flags_restorer = ScopeExit([
      require = FLAGS_vector_index_require_parent_data_compacted_before_split,
      force_not_compacted = tablet::TEST_vector_index_force_parent_data_not_compacted,
      skip_compaction = tablet::TEST_skip_vector_index_post_split_compaction] {
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_vector_index_require_parent_data_compacted_before_split) = require;
    ANNOTATE_UNPROTECTED_WRITE(
        tablet::TEST_vector_index_force_parent_data_not_compacted) = force_not_compacted;
    ANNOTATE_UNPROTECTED_WRITE(
        tablet::TEST_skip_vector_index_post_split_compaction) = skip_compaction;
  });

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, /* start_row = */ 0, kNumRows - 1));

  // Wait for all intents are applied and flush tablets.
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);

  // Trigger tablet split for the only tablet.
  LOG(INFO) << "Splitting tablet " << peers.back()->tablet_id();
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), peers.back()->tablet_id()));

  // Make sure parent tablet got cleaned up.
  SleepFor(MonoDelta::FromSeconds(
      2 * ANNOTATE_UNPROTECTED_READ(FLAGS_cleanup_split_tablets_interval_sec)));

  // Make sure all peers meta data was updated.
  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_EQ(peers.size(), 2 * cluster_->num_tablet_servers());
  for (const auto& peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    LOG(INFO) << "Checking parent data compaction status for peer "
              << peer->permanent_uuid() << " tablet " << tablet->tablet_id();
    ASSERT_TRUE(tablet->metadata()->rocksdb_parent_data_compacted());
    ASSERT_TRUE(tablet->vector_indexes().ParentDataCompacted());
  }

  // Let's be explicit on the exected parent data compaction state.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_require_parent_data_compacted_before_split) = true;

  // Simulate vector index post-split compaction still being in progress.
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("test"));
  const auto tablet_ids = ListTabletIdsForTable(cluster_.get(), table_id);
  ASSERT_EQ(tablet_ids.size(), 2);
  ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_vector_index_force_parent_data_not_compacted) = true;

  // Invoke split and check the required reason for the block is being logged. The logs scan
  // is required because the split is done asynchronously and has several steps.
  {
    auto log_waiter = StringWaiterLogSink("Tablet has orphaned post-split data");
    auto status = InvokeSplitTabletRpc(cluster_.get(), *tablet_ids.begin());
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
  }

  // Validate that the split does not wait for vector index parent data to be compacted if the
  // flag is not set. Vector index post-split compaction is skipped, so the new children keep
  // their inherited parent data while RocksDB post-split compaction completes.
  ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_vector_index_force_parent_data_not_compacted) = false;
  ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_skip_vector_index_post_split_compaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_require_parent_data_compacted_before_split) = false;

  const auto tablet_ids_before_split = ListActiveTabletIdsForTable(cluster_.get(), table_id);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), *tablet_ids.begin()));

  // The wait above returns as soon as RocksDB post-split compaction is done, so the new children
  // must be RocksDB compacted with vector index parent data still in place. Only the new children
  // are inspected, hence there's no need to wait for the parent tablet cleanup.
  size_t new_tablet_peers = 0;
  for (const auto& peer : ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"))) {
    if (tablet_ids_before_split.contains(peer->tablet_id())) {
      continue;
    }
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    LOG(INFO) << "Checking parent data compaction status for peer "
              << peer->permanent_uuid() << " tablet " << tablet->tablet_id();
    ASSERT_TRUE(tablet->metadata()->rocksdb_parent_data_compacted());
    ASSERT_FALSE(tablet->vector_indexes().ParentDataCompacted());
    ++new_tablet_peers;
  }

  ASSERT_EQ(new_tablet_peers, 2 * cluster_->num_tablet_servers());
}

// Split children of an index with payloads filter vector searches by their key bounds only until
// the vector index post-split compaction removes the inherited parent data.
TEST_P(PgDistributedVectorIndexTest, KeyBoundsFilterDroppedAfterPostSplitCompaction) {
  constexpr size_t kNumRows = 80;

  auto flags_restorer = ScopeExit([
      require = FLAGS_vector_index_require_parent_data_compacted_before_split,
      skip = tablet::TEST_skip_vector_index_post_split_compaction] {
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_vector_index_require_parent_data_compacted_before_split) = require;
    ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_skip_vector_index_post_split_compaction) = skip;
  });
  // Without payloads, searches resolve rows through the reverse mapping and use no key bounds.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_store_payload) = true;
  // Keep the inherited vector index data, and do not wait for it to be compacted after the split.
  ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_skip_vector_index_post_split_compaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_require_parent_data_compacted_before_split) = false;

  std::atomic<size_t> num_filtered_searches{0};
  SyncPoint::GetInstance()->SetCallBack(
      "DocVectorIndexImpl::SearchWithinKeyBounds:KeyBoundsFilter",
      [&num_filtered_searches](void*) { ++num_filtered_searches; });
  SyncPoint::GetInstance()->EnableProcessing();
  auto sync_point_restorer = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, /* start_row = */ 0, kNumRows - 1, /* keep_vectors = */ true));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  const auto parent_id = peers.front()->tablet_id();
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), parent_id));

  auto query_vector = Vector(RandomUniformInt(0UL, kNumRows - 1));
  ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));
  ASSERT_GT(num_filtered_searches.load(), 0);

  ANNOTATE_UNPROTECTED_WRITE(tablet::TEST_skip_vector_index_post_split_compaction) = false;
  // The parent is destroyed in background, so only the children are checked.
  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  std::erase_if(peers, [&parent_id](const auto& peer) { return peer->tablet_id() == parent_id; });
  ASSERT_EQ(peers.size(), 2 * cluster_->num_tablet_servers());
  for (const auto& peer : peers) {
    ASSERT_RESULT(peer->shared_tablet())->TriggerPostSplitCompactionIfNeeded();
  }
  ASSERT_OK(WaitFor([&peers]() -> Result<bool> {
    for (const auto& peer : peers) {
      if (!VERIFY_RESULT(peer->shared_tablet())->vector_indexes().ParentDataCompacted()) {
        return false;
      }
    }
    return true;
  }, 30s * kTimeMultiplier, "Vector index post-split compaction"));

  num_filtered_searches = 0;
  ASSERT_RESULT(FetchAndVerifyOrder(conn, query_vector, kNumRows));
  ASSERT_EQ(num_filtered_searches.load(), 0);
}

// Simulates a binary rollback that dropped KvStoreInfo.split_generation (superblock 0) while the
// vector index still has the generation. Bootstrap must restore it so the next split increments
// past that value.
TEST_P(PgDistributedVectorIndexTest, SplitGenerationRestoredAfterSuperblockReset) {
  constexpr size_t kNumRows = 80;
  num_pre_split_tablets_ = 1;
  auto conn = ASSERT_RESULT(MakeIndex());
  ASSERT_OK(InsertRows(conn, /* start_row = */ 0, kNumRows - 1));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto leaders = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(leaders.size(), 1);
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      cluster_.get(), leaders.front()->tablet_id()));
  SleepFor(MonoDelta::FromSeconds(
      2 * ANNOTATE_UNPROTECTED_READ(FLAGS_cleanup_split_tablets_interval_sec)));

  std::unordered_map<TabletId, uint64_t> expected_generation;
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_FALSE(peers.empty());
  for (const auto& peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    const auto gen = tablet->metadata()->split_generation();
    // Parent tablets keep generation 0; only split children have a value to restore.
    if (gen == 0) {
      continue;
    }
    ASSERT_EQ(tablet->vector_indexes().MaxPersistedSplitGeneration(), gen);
    expected_generation.emplace(tablet->tablet_id(), gen);
    tablet->metadata()->set_split_generation(0);
    ASSERT_OK(tablet->metadata()->Flush());
    ASSERT_EQ(tablet->metadata()->split_generation(), 0);
  }
  ASSERT_FALSE(expected_generation.empty());

  ASSERT_OK(RestartCluster());

  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  size_t restored_replicas = 0;
  for (const auto& peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    auto it = expected_generation.find(tablet->tablet_id());
    if (it == expected_generation.end()) {
      continue;
    }
    ++restored_replicas;
    ASSERT_EQ(tablet->metadata()->split_generation(), it->second);
    ASSERT_EQ(tablet->vector_indexes().MaxPersistedSplitGeneration(), it->second);
  }
  ASSERT_EQ(restored_replicas, expected_generation.size() * cluster_->num_tablet_servers());

  // The next split must continue from the restored generation, otherwise the new children would
  // not treat their inherited vectors as parent data.
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("test"));
  const auto [split_source_id, source_generation] = *expected_generation.begin();
  const auto tablet_ids_before_split = ListActiveTabletIdsForTable(cluster_.get(), table_id);

  // A freshly restarted master rejects split candidates until it has refreshed tablespace info.
  ASSERT_OK(WaitFor([this, id = split_source_id]() -> Result<bool> {
    auto status = InvokeSplitTabletRpc(cluster_.get(), id);
    if (!status.ok()) {
      LOG(INFO) << "Split RPC is not accepted yet: " << status;
    }
    return status.ok();
  }, 60s * kTimeMultiplier, "Split RPC accepted"));

  // The children's split generation is set on tablet open, so there's no need to wait for their
  // post-split compaction.
  ASSERT_OK(WaitForTableActiveTabletLeadersPeers(
      cluster_.get(), table_id, tablet_ids_before_split.size() + 1));
  ASSERT_OK(WaitAllReplicasReady(cluster_.get(), table_id, 30s * kTimeMultiplier));

  size_t next_generation_replicas = 0;
  for (const auto& peer : ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"))) {
    if (tablet_ids_before_split.contains(peer->tablet_id())) {
      continue;
    }
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    ASSERT_EQ(tablet->metadata()->split_generation(), source_generation + 1);
    ASSERT_EQ(tablet->vector_indexes().MaxPersistedSplitGeneration(), source_generation + 1);
    ++next_generation_replicas;
  }
  ASSERT_EQ(next_generation_replicas, 2 * cluster_->num_tablet_servers());
}

namespace {

Result<master::TableInfoPtr> FindVectorIndexOnMaster(MiniCluster& cluster) {
  auto& catalog_manager = VERIFY_RESULT(cluster.GetLeaderMiniMaster())->catalog_manager();
  for (const auto& table : catalog_manager.GetTables(master::GetTablesMode::kAll)) {
    if (table->name() == kVectorIndexName) {
      return table;
    }
  }
  return STATUS_FORMAT(NotFound, "No table $0 on the master", kVectorIndexName);
}

Result<master::TableInfoPtr> WaitForPreparingVectorIndex(MiniCluster& cluster) {
  master::TableInfoPtr index;
  RETURN_NOT_OK(WaitFor([&cluster, &index]() -> Result<bool> {
    auto result = FindVectorIndexOnMaster(cluster);
    if (!result.ok()) {
      return false;
    }
    index = *result;
    return index->IsPreparing();
  }, 30s * kTimeMultiplier, "Vector index PREPARING"));
  return index;
}

Result<std::unordered_set<TabletId>> TabletsWithVectorIndex(
    MiniCluster& cluster, const TableId& index_id) {
  std::unordered_set<TabletId> result;
  for (const auto& peer : VERIFY_RESULT(
           ListTabletPeersForTableName(&cluster, "test", ListPeersFilter::kLeaders))) {
    auto indexes = VERIFY_RESULT(peer->shared_tablet())->vector_indexes().List();
    if (indexes && std::ranges::any_of(*indexes, [&index_id](const auto& index) {
          return index->table_id() == index_id;
        })) {
      result.insert(peer->tablet_id());
    }
  }
  return result;
}

} // namespace

// A master that loads the sys catalog while a vector index of a table with several tablets is
// PREPARING must send AddTableToTablet to all of these tablets. See issue #38982.
TEST_P(PgDistributedVectorIndexTest, CreateIndexAcrossMasterRestart) {
  constexpr size_t kNumRows = 30;
  constexpr size_t kNumTablets = 3;
  num_pre_split_tablets_ = kNumTablets;

  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_tablet_to_table_task_enabled) = true;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this] {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(CreateIndex(conn));
  });

  auto index_id = ASSERT_RESULT(WaitForPreparingVectorIndex(*cluster_))->id();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_tablet_to_table_task_enabled) = false;
  ASSERT_OK(RestartMaster());
  thread_holder.JoinAll();

  ASSERT_EQ(ASSERT_RESULT(TabletsWithVectorIndex(*cluster_, index_id)).size(), kNumTablets);
  ASSERT_NO_FATALS(VerifyRead(conn, kNumRows, AddFilter::kFalse));
}

// A vector index stays PREPARING after a master failover until all of its tablets have added it,
// also when some of them added it before the failover. If it became RUNNING earlier, the next
// master leader would not send AddTableToTablet to the remaining tablets. The new leader resends
// AddTableToTablet to the tablets which already added the index, which must accept it. See issue
// #38982.
TEST_P(PgDistributedVectorIndexTest, CreateIndexWithLateTabletAcrossMasterRestarts) {
  constexpr size_t kNumRows = 30;
  constexpr size_t kNumTablets = 3;
  num_pre_split_tablets_ = kNumTablets;

  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), kNumTablets);
  const auto late_tablet_id = peers.front()->tablet_id();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_table_to_tablet_id) = late_tablet_id;
  std::atomic<int32_t> create_index_pid{0};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &create_index_pid] {
    auto conn = ASSERT_RESULT(Connect());
    create_index_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
    ASSERT_OK(CreateIndex(conn));
  });
  // If the late tablet never gets the index, CREATE INDEX never returns: the backend polls for the
  // index to be ready without checking for interrupts. Kill it, so the thread can be joined.
  auto kill_create_index = ScopeExit([&create_index_pid] {
    if (HasFailure() && create_index_pid) {
      kill(create_index_pid, SIGKILL);
    }
  });

  auto index_id = ASSERT_RESULT(WaitForPreparingVectorIndex(*cluster_))->id();
  ASSERT_OK(WaitFor([this, &index_id]() -> Result<bool> {
    return VERIFY_RESULT(TabletsWithVectorIndex(*cluster_, index_id)).size() == kNumTablets - 1;
  }, 30s * kTimeMultiplier, "Vector index added to all tablets but the late one"));

  ASSERT_OK(RestartMaster());

  // Wait until the AddTableToTablet tasks of the new master leader have finished on all tablets but
  // the late one.
  auto index = ASSERT_RESULT(FindVectorIndexOnMaster(*cluster_));
  ASSERT_OK(WaitFor([&index, &late_tablet_id]() {
    std::vector<server::MonitoredTaskPtr> add_table_tasks;
    for (const auto& task : index->GetTasks()) {
      if (task->type() == server::MonitoredTaskType::kAddTableToTablet) {
        add_table_tasks.push_back(task);
      }
    }
    return add_table_tasks.size() == 1 &&
           add_table_tasks.front()->description().find(late_tablet_id) != std::string::npos;
  }, 30s * kTimeMultiplier, "AddTableToTablet tasks finished on all tablets but the late one"));
  ASSERT_TRUE(index->IsPreparing());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_table_to_tablet_id) = "";
  ASSERT_OK(RestartMaster());
  thread_holder.JoinAll();

  ASSERT_EQ(ASSERT_RESULT(TabletsWithVectorIndex(*cluster_, index_id)).size(), kNumTablets);
  ASSERT_NO_FATALS(VerifyRead(conn, kNumRows, AddFilter::kFalse));
}

// The tablets of the indexed table include a split parent which a snapshot schedule retains as
// hidden. A master which loads the vector index as PREPARING must promote it once the active
// tablets have added it, as at creation. See issue #38982.
TEST_P(PgDistributedVectorIndexTest, CreateIndexWithHiddenSplitParentAcrossMasterRestart) {
  constexpr size_t kNumRows = 40;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
  num_pre_split_tablets_ = 1;

  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());

  auto conn = ASSERT_RESULT(MakeTable());
  ASSERT_OK(InsertRows(conn, 1, kNumRows));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());
  ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, DbName(), client::WaitSnapshot::kTrue, 10min, 20min));

  auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  const auto parent_id = peers.front()->tablet_id();
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(cluster_.get(), parent_id));
  ASSERT_OK(WaitFor([this, &parent_id]() -> Result<bool> {
    auto& catalog_manager = VERIFY_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();
    return VERIFY_RESULT(catalog_manager.GetTabletInfo(parent_id))->LockForRead()->is_hidden();
  }, 30s * kTimeMultiplier, "Split parent hidden"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_tablet_to_table_task_enabled) = true;
  std::atomic<int32_t> create_index_pid{0};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &create_index_pid] {
    auto conn = ASSERT_RESULT(Connect());
    create_index_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
    ASSERT_OK(CreateIndex(conn));
  });
  // CREATE INDEX does not return while the index is PREPARING, and it does not check for
  // interrupts. Kill it on failure, so the thread can be joined.
  auto kill_create_index = ScopeExit([&create_index_pid] {
    if (HasFailure() && create_index_pid) {
      kill(create_index_pid, SIGKILL);
    }
  });

  auto index_id = ASSERT_RESULT(WaitForPreparingVectorIndex(*cluster_))->id();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_stuck_add_tablet_to_table_task_enabled) = false;
  ASSERT_OK(RestartMaster());

  ASSERT_OK(WaitFor([this] {
    auto index = FindVectorIndexOnMaster(*cluster_);
    return index.ok() && !(*index)->IsPreparing();
  }, 30s * kTimeMultiplier, "Vector index RUNNING"));
  thread_holder.JoinAll();

  ASSERT_EQ(ASSERT_RESULT(TabletsWithVectorIndex(*cluster_, index_id)).size(), 2);
  ASSERT_NO_FATALS(VerifyRead(conn, kNumRows, AddFilter::kFalse));
}

}  // namespace yb::pgwrapper
