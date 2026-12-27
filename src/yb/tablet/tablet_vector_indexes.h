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

#pragma once

#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

#include "yb/common/entity_ids_types.h"

#include "yb/hnsw/hnsw_fwd.h"

#include "yb/qlexpr/qlexpr_fwd.h"

#include "yb/rocksdb/listener.h"

#include "yb/rpc/scheduler.h"

#include "yb/tablet/tablet_component.h"
#include "yb/tablet/tablet_options.h"

#include "yb/util/semaphore.h"
#include "yb/util/shutdown_controller.h"

namespace yb {

class ScopedRWOperation;

}

namespace yb::tablet {

class VectorIndexList {
 public:
  VectorIndexList() = default;
  explicit VectorIndexList(docdb::DocVectorIndexesPtr list) : list_(std::move(list)) {}

  void EnableAutoCompactions();
  void Compact(rocksdb::CompactionReason reason);
  // Flushes every index, also after one fails, and returns the first failure. An index that is
  // shutting down is skipped, since only a drop shuts down a single index; Tablet::Flush reports
  // tablet shutdown itself.
  Status Flush();
  Status WaitForCompaction();
  Status WaitForFlush();
  // Returns true if this list is empty or every index has compacted inherited parent data for
  // its tablet's split_generation.
  bool ParentDataCompacted() const;

  // Returns the total size in bytes occupied on disk by all vector indexes in this list.
  uint64_t OnDiskSize() const;

  std::string ToString() const;

  explicit operator bool() const {
    return list_ != nullptr;
  }

  const docdb::DocVectorIndexes& operator*() const {
    return *list_;
  }

  const docdb::DocVectorIndexes* operator->() const {
    return list_.get();
  }

  // Returns the underlying collection of vector indexes, for passing into APIs that operate on it
  // directly (e.g. the docdb write/apply path).
  const docdb::DocVectorIndexesPtr& impl() const {
    return list_;
  }

 private:
  docdb::DocVectorIndexesPtr list_;
};

class TabletVectorIndexes :
    public TabletComponent,
    public docdb::DocVectorMetadataIteratorProvider {
 public:
  TabletVectorIndexes(
      Tablet* tablet,
      const VectorIndexThreadPoolProvider& thread_pool_provider,
      Semaphore* backfill_semaphore,
      const VectorIndexCompactionTokenProvider& compaction_token_provider,
      const hnsw::BlockCachePtr& block_cache,
      MetricRegistry* metric_registry);

  Status Open(const docdb::ConsensusFrontier* frontier);

  // Creates vector index for specified index and indexed tables.
  // bootstrap is set to true only during initial tablet bootstrap, so nobody should
  // hold external pointer to vector index list at this moment.
  Status CreateIndex(
      const TableInfo& index_table, const TableInfoPtr& indexed_table, bool bootstrap)
      EXCLUDES(vector_indexes_mutex_);

  // As CreateIndex, but does nothing if the index exists. A new master leader resends
  // AddTableToTablet to all tablets of a vector index that is still PREPARING, including the ones
  // which already added it.
  Status CreateIndexIfMissing(
      const TableInfo& index_table, const TableInfoPtr& indexed_table, bool bootstrap)
      EXCLUDES(vector_indexes_mutex_);

  // Takes the index out of the tablet and stops it, see DocVectorIndex::StartDestroy. Marks its
  // storage as removed, see docdb::MarkRemovedVectorIndexStorage, for PrepareAddIndex. Returns the
  // completion of the removal, which destroys the storage, in the background unless the index was
  // skipped, see ScheduleDestroy. The caller runs it once the tablet metadata no longer lists the
  // index; dropping it keeps the storage.
  Result<std::function<void()>> Remove(const TableId& table_id) EXCLUDES(vector_indexes_mutex_);

  // Called before the tablet metadata lists the vector index. Waits for the destroy that an earlier
  // removal of the index scheduled, since it deletes the storage the index uses, and deletes that
  // storage if a crash left it, see Remove. Only Raft applies remove indexes, one at a time like
  // the caller, so none is queued after the wait.
  Status PrepareAddIndex(const TableId& table_id, const qlexpr::IndexInfo& index_info);

  // Instantiates vector indexes of the given indexed table that were skipped because the indexed
  // column was missing from the schema (see DoCreateIndex), once an alter brings the column back.
  Status CreateSkippedIndexes(const TableInfoPtr& indexed_table, bool bootstrap)
      EXCLUDES(vector_indexes_mutex_);

  // Returns a collection of vector indexes for the given vector index table ids. Returns an empty
  // list if at least one vector indexes is not found by the give table id. The order of vector
  // indexes in the returned collection is not guaranteed to be preserved.
  VectorIndexList Collect(
      const std::vector<TableId>& table_ids) EXCLUDES(vector_indexes_mutex_);

  // Returns the current list of vector indexes. The list stays valid while shutdown is in progress
  // and becomes empty only after CompleteShutdown tears the indexes down.
  VectorIndexList List() const EXCLUDES(vector_indexes_mutex_);

  // Returns true if at least one vector index on this tablet has not finished backfilling. Used to
  // postpone tablet splitting until the backfill completes (see GH#32321).
  bool HasActiveBackfill() const EXCLUDES(vector_indexes_mutex_);

  // Earliest backfill time of the active vector indexes not done backfilling, or kMax: each
  // backfill reads at that time until done, so its history must not be garbage collected.
  HybridTime AllowedHistoryCutoff() const EXCLUDES(vector_indexes_mutex_);

  // Returns true if there are no vector indexes, or every open vector index has compacted
  // inherited parent data for its tablet's split_generation.
  bool ParentDataCompacted() const EXCLUDES(vector_indexes_mutex_);

  // Returns true if a post-split compaction is still required to drop inherited parent data.
  // Always false when vector_index_include_into_post_split_compaction is off, as in that case no
  // vector index post-split compaction is ever scheduled.
  bool PostSplitCompactionRequired() const EXCLUDES(vector_indexes_mutex_);

  void LaunchBackfillsIfNecessary();

  // Writes, in the background, the vector reverse mapping entries of the rows the table had on the
  // tablet before it was added, see TableInfoPB::vector_reverse_mapping_repair_pending.
  void ScheduleReverseMappingRepair(const TableId& table_id) EXCLUDES(tasks_mutex_);

  // Reloads TableInfo::vector_index_deactivated_ht of every index from the tablet metadata, after
  // an alter changed the index map of an indexed table, and flushes the deactivated indexes.
  void RefreshDeactivation() EXCLUDES(vector_indexes_mutex_);

  // Flushes deactivated indexes holding unflushed rows. Nothing else flushes them since they get no
  // new rows, while their unflushed rows keep the log and the intents DB from being cleaned up.
  void FlushDeactivated() EXCLUDES(vector_indexes_mutex_);

  // Advances the flushed OpId of deactivated indexes holding nothing unflushed to op_id, the
  // regular DB's flushed OpId. Otherwise it stays where the index was deactivated, and bootstrap
  // replays all the log after it.
  void AdvanceDeactivatedFlushedOpIds(const OpId& op_id) EXCLUDES(vector_indexes_mutex_);

  // Relaunches backfills after a restore replaced the storages: the restored checkpoint could have
  // been taken before a backfill finished, e.g. by a replica still bootstrapping.
  void ScheduleBackfillAfterRestore();

  // Binds the scheduler used to retry backfills aborted by an operation pause.
  void SetScheduler(rpc::Scheduler* scheduler);

  // Cancels the pending backfill retry and waits for a running one. Called on tablet shutdown only:
  // a truncate or a restore shuts this component down just to replace the storages and re-opens it
  // right after, and the retry has to survive that.
  void StopBackfillRetry();

  void StartShutdown();
  void CompleteShutdown(std::vector<std::string>& out_paths);

  // Waits for the destroys of the removed indexes, see Remove.
  void WaitPendingDestroys();
  bool ShutdownStarted() const { return !shutdown_controller_.IsRunning(); }
  // Adds finished and failed vector index backfills to the tablet status.
  void FillBackfillStatus(TabletStatusPB& tablet_status);

  docdb::DocVectorIndexPtr IndexForTable(
      const TableId& table_id) const EXCLUDES(vector_indexes_mutex_);

  // Stamps `frontier` as flushed on every vector index not flushed at its OpId yet, see
  // DocVectorIndex::ModifyFlushedFrontier.
  Status ModifyFlushedFrontier(
      const docdb::ConsensusFrontier& frontier, rocksdb::FrontierModificationMode mode);

  void FillPersistentStates(
      boost::container::small_vector_base<VectorIndexPersistentState>& out,
      bool invalid_if_no_new_data);

  // Lowers the schema versions in `min_schema_versions` to those of the data the indexes have not
  // flushed. Bootstrap replays it into them, decoding the rows with the schema packings they were
  // written with, even if the regular DB repacked them (GH#35466).
  void FillMinSchemaVersion(docdb::CotableSchemaVersionMap* min_schema_versions) const;

  bool TEST_HasIndexes() const {
    return has_vector_indexes_.load();
  }

  // Checks the specified vector index, see CheckVectorIndex.
  Result<VectorIndexCheckResultPB> Check(
      const TableId& index_table_id, size_t max_inconsistencies, CoarseTimePoint deadline)
      EXCLUDES(vector_indexes_mutex_);

  Result<docdb::IntentAwareIteratorWithBounds> CreateVectorMetadataIterator(
      const ReadHybridTime& read_ht, docdb::DocDBStatistics* statistics) const override;

  HybridTime MinRunningHybridTime() const override;

  // The table tombstone of an in-place truncate is kept while a vector index of the table could
  // hold vectors of the truncated rows, which only the tombstone tells dead, see
  // DocVectorIndexContext::IndexedTableTombstoneTime.
  bool ShouldKeepTableTombstone(
      Slice table_key_prefix, HybridTime hybrid_time) const override;

  void SetHasVectorDeletion() {
    has_vector_deletion_.store(true);
  }

  bool has_vector_deletion() {
    return has_vector_deletion_.load();
  }

  // Largest split_generation recorded by InitFrontiers() across open indexes, 0 if none.
  uint64_t MaxPersistedSplitGeneration() const EXCLUDES(vector_indexes_mutex_);

  // Converts a set of storages, positional in the current list, to resume states that apply each
  // of them from the beginning of a transaction.
  docdb::ApplyResumeStatesPtr ResumeStatesFromStorages(
      const docdb::StorageSet& storages, const SubtxnSet& aborted) const;

 private:
  void ScheduleBackfill(
      const docdb::DocVectorIndexPtr& vector_index, const TableInfoPtr& indexed_table, Slice key,
      HybridTime backfill_ht, OpId op_id, std::shared_ptr<ScopedRWOperation> read_op);

  // Re-runs LaunchBackfillsIfNecessary after a delay, replacing the retry scheduled before it.
  void ScheduleBackfillRetry(std::chrono::steady_clock::duration delay);

  Status Backfill(
      const docdb::DocVectorIndexPtr& vector_index, const TableInfo& indexed_table, Slice key,
      HybridTime backkfill_ht, OpId op_id);

  // Waits for the applies of the transactions committed at or before backfill_ht, including those
  // whose apply op has not arrived. The backfill reads the rows such an apply has not reached yet
  // from the intents, but the apply writes their reverse mappings only when it reaches them, and a
  // compaction drops a vector without one.
  // Returns TryAgain when the tablet storages are being replaced, vector_index is removed, or the
  // status requests failed.
  Status WaitForAppliesBefore(
      const docdb::DocVectorIndex& vector_index, HybridTime backfill_ht);

  // Waits for a turn to scan the table, for a backfill of vector_index, or for a reverse mapping
  // repair if it is null. The turn ends when the returned lock is released.
  // The caller must not hold a blocking ScopedRWOperation: a storage replacement drains those
  // before it stops this wait.
  Result<std::unique_lock<Semaphore>> WaitForBackfillTurn(
      const docdb::DocVectorIndex* vector_index);

  // Returns an error if a backfill of vector_index, or a reverse mapping repair if it is null, must
  // stop waiting: TryAgain if it should be launched again later.
  Status CheckStopBackfillWait(const docdb::DocVectorIndex* vector_index) const;

  // Whether vector_index itself is listed, not another index created later for the same table id.
  bool IsListed(const docdb::DocVectorIndex& vector_index) const EXCLUDES(vector_indexes_mutex_);

  Status RepairReverseMapping(const TableId& table_id);

  // The vector indexes of indexed_table_id.
  std::vector<docdb::DocVectorIndexPtr> IndexesOf(const TableId& indexed_table_id);

  // The error of the failed repair of indexed_table_id, OK when it has not failed.
  Status RepairFailure(const TableId& indexed_table_id) EXCLUDES(tasks_mutex_);

  Status DoCreateIndex(
      const TableInfo& index_table, const TableInfoPtr& indexed_table, bool allow_inplace_insert)
      REQUIRES(vector_indexes_mutex_);

  docdb::DocVectorIndexPtr IndexForTableUnlocked(
      const TableId& table_id) const REQUIRES_SHARED(vector_indexes_mutex_);

  docdb::DocVectorIndexPtr RemoveTableFromList(const TableId& table_id)
      REQUIRES(vector_indexes_mutex_);

  void DestroySkippedIndexStorage(const TableInfoPtr& table_info);

  // Destroy waits for the inserts of the index queued in the shared insert pool, e.g. a whole
  // chunk of a backfill, so the Raft apply that removes the index does not run it, unless the pool
  // refuses the task on tserver shutdown, see PendingDestroys::Task.
  void ScheduleDestroy(docdb::DocVectorIndexPtr index);

  const VectorIndexThreadPoolProvider thread_pool_provider_;
  Semaphore* const backfill_semaphore_;
  const VectorIndexCompactionTokenProvider compaction_token_provider_;
  const hnsw::BlockCachePtr block_cache_;
  const MemTrackerPtr mem_tracker_;
  MetricRegistry* metric_registry_ = nullptr;

  std::atomic<bool> has_vector_indexes_{false};
  std::atomic<bool> has_vector_deletion_{false};

  mutable std::shared_mutex vector_indexes_mutex_;
  std::unordered_map<TableId, docdb::DocVectorIndexPtr> vector_indexes_map_
      GUARDED_BY(vector_indexes_mutex_);
  docdb::DocVectorIndexesPtr vector_indexes_list_ GUARDED_BY(vector_indexes_mutex_);

  ShutdownController shutdown_controller_;

  // Removed indexes not destroyed yet. Shared with the task that destroys them, which still uses it
  // after Wait returns.
  class PendingDestroys;
  const std::shared_ptr<PendingDestroys> pending_destroys_;

  rpc::Scheduler* scheduler_ = nullptr;
  // Serializes ScheduledTaskTracker::Schedule, which aborts the pending task and overwrites its id
  // without any synchronization of its own. Never held across CompleteShutdown, which waits for a
  // running retry that takes this mutex itself.
  std::mutex backfill_retry_mutex_;
  rpc::ScheduledTaskTracker backfill_retry_task_;
  std::atomic<bool> backfills_launched_{false};
  // A backfill asked for a retry and no retry has evaluated the indexes since.
  std::atomic<bool> backfill_retry_pending_{false};

  std::mutex tasks_mutex_;
  // Tables with a reverse mapping repair queued or running.
  std::unordered_set<TableId> repairs_in_flight_ GUARDED_BY(tasks_mutex_);
  // Tables whose repair failed with an error that is not retried until the tablet restarts.
  std::unordered_map<TableId, Status> failed_repairs_ GUARDED_BY(tasks_mutex_);
  // Vector indexes with a backfill queued or running.
  std::unordered_set<TableId> backfills_in_flight_ GUARDED_BY(tasks_mutex_);
};

}  // namespace yb::tablet
