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

#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <span>
#include <unordered_set>

#include "yb/rpc/rpc_fwd.h"

#include "yb/storage/storage_types.h"

#include "yb/util/env.h"
#include "yb/util/kv_util.h"
#include "yb/util/locks.h"
#include "yb/util/shutdown_controller.h"
#include "yb/util/status_callback.h"
#include "yb/util/strongly_typed_bool.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/vector_index_if.h"
#include "yb/vector_index/vector_lsm_deletions.h"
#include "yb/vector_index/vector_lsm_metrics.h"

namespace yb {

class PriorityThreadPoolToken;
using PriorityThreadPoolTokenPtr = std::shared_ptr<PriorityThreadPoolToken>;
class PriorityThreadPoolSuspender;

}

namespace yb::vector_index {

class VectorLSMFileRemover;
class VectorLSMFileMetaData;
using VectorLSMFileMetaDataPtr = std::shared_ptr<VectorLSMFileMetaData>;

struct VectorLSMChunkFileSizes {
  uint64_t index_file = 0;

  // Size of the vector payload file, 0 when the chunk has no payload file.
  uint64_t payload_file = 0;

  uint64_t total() const {
    return index_file + payload_file;
  }

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(index_file, payload_file);
  }
};

template<IndexableVectorType Vector>
using VectorLSMInsertEntry = VectorIndexEntry<Vector>;

struct VectorLSMInsertContext {
  const storage::UserFrontiers* frontiers = nullptr;
  size_t chunk_size = 0;
  rocksdb::Cache::ReservationMode reservation_mode =
      rocksdb::Cache::ReservationMode::kAlways;
  // When set, a non empty insert adds a hold on its chunk here. While held, the chunk is not saved,
  // and therefore not merged. A merge drops the vectors whose reverse mappings it does not find, so
  // the caller must keep the hold until the write that carries the reverse mappings of the inserted
  // vectors is visible to readers, and should release it right after.
  VectorLSMChunkHolds* chunk_holds = nullptr;
  // Deletions of vectors in any chunk. They take capacity of the chunk the insert goes to, which
  // keeps them until it is saved.
  std::span<const VectorLSMDeletion> deletions = {};
  // The smallest hybrid time the inserted vectors were written at, invalid when unknown.
  HybridTime min_vector_hybrid_time = HybridTime::kInvalid;
  // Whether to wait while vector_index_max_insert_tasks are taken by other inserts that wait. An
  // applied write must not wait: it runs under the Raft lock of the tablet.
  WaitForFreeTasks wait_for_free_tasks = WaitForFreeTasks::kFalse;
};

template<IndexableVectorType Vector,
         ValidDistanceResultType DistanceResult>
struct VectorLSMOptions;

template<IndexableVectorType Vector,
         ValidDistanceResultType DistanceResult>
class VectorLSMInsertRegistry;

template<IndexableVectorType Vector,
         ValidDistanceResultType DistanceResult>
class VectorLSMMergeRegistry;

class VectorLSMMergeFilter {
 public:
  virtual ~VectorLSMMergeFilter() = default;

  // payload is attached to the vector, empty when the vector has no payload.
  virtual storage::FilterDecision Filter(VectorId vector_id, Slice payload) = 0;

  // A lower bound of the write times of the vectors kept so far, kMin when unknown. Could be above
  // the write time of a kept vector which is dead already.
  virtual HybridTime MinKeptVectorHybridTime() const {
    return HybridTime::kMin;
  }

  // Reads below it could miss the vectors the filter drops, kMin when there are no such reads.
  // Recorded in the output chunks, see VectorLSMOptions::compaction_frontier.
  virtual HybridTime HistoryCutoff() const {
    return HybridTime::kMin;
  }
};
using VectorLSMMergeFilterPtr = std::unique_ptr<VectorLSMMergeFilter>;

// Whether vectors were normalized to unit length before they were stored, see
// VectorLSMChunkPB::vectors_normalized.
YB_STRONGLY_TYPED_BOOL(VectorsNormalized);

// Returns the hybrid time the vector with the payload was written at, invalid when unknown.
using VectorWriteTimeExtractor = std::function<Result<HybridTime>(Slice payload)>;

template<IndexableVectorType Vector,
         ValidDistanceResultType DistanceResult>
struct VectorLSMOptions {
  using VectorIndexTraits = vector_index::VectorIndexTraitsPtr<Vector, DistanceResult>;
  using MergeFilterFactory = std::function<Result<VectorLSMMergeFilterPtr>()>;
  using FrontiersFactory   = std::function<storage::UserFrontiersPtr()>;
  using FrontierDurabilityWaiter = std::function<void(const storage::UserFrontier&)>;
  using DeletionsCutoffProvider = std::function<Result<HybridTime>()>;
  using CompactionFrontierFactory = std::function<storage::UserFrontierPtr(HybridTime)>;

  std::string log_prefix;
  std::string storage_dir;
  VectorIndexTraits vector_index_traits;
  rpc::ThreadPool* thread_pool;
  rpc::ThreadPool* insert_thread_pool;
  PriorityThreadPoolTokenPtr compaction_token;
  FrontiersFactory frontiers_factory;
  // Blocks until the ops up to the frontier are durable in the WAL.
  // A chunk is added to the manifest only after that, otherwise a power loss could drop from the
  // WAL the ops the flushed frontier covers.
  FrontierDurabilityWaiter wait_frontier_durable;
  MergeFilterFactory vector_merge_filter_factory;
  // Returns the hybrid time at or below which a compaction removes the deleted vectors. Every
  // deletion at or below it, and every vector written at or below it, must be inserted already.
  // When not set, compactions keep the deleted vectors.
  DeletionsCutoffProvider deletions_cutoff = {};
  // Returns the frontier merged into the largest frontier of the output chunks of a compaction
  // with the passed cutoff, as a regular DB compaction records its history cutoff. Reads below it
  // could miss the vectors the compaction removed.
  CompactionFrontierFactory compaction_frontier = {};
  // Drops the frontier fields whose merge is not idempotent. A compaction that ends an output chunk
  // in the middle of an input chunk passes that chunk's frontiers through it to the next output, so
  // such fields reach one output only.
  FrontiersModifier drop_non_idempotent_frontiers = {};
  // Without it, the vectors written above the hybrid time filter of their chunk stay, see
  // VectorLSMChunkPB::hybrid_time_filter.
  VectorWriteTimeExtractor write_time_extractor = {};
  std::string file_extension;
  MetricEntityPtr metric_entity;
  size_t block_cache_capacity = 0;
  // Charged with the vectors queued for insertion, until their insert task is done. Can be null.
  MemTrackerPtr insert_queue_mem_tracker = nullptr;

  // Whether newly created chunks store payloads attached to vectors, see StoreVectorPayload.
  vector_index::StoreVectorPayload store_vector_payload = vector_index::StoreVectorPayload::kFalse;

  // Set for cosine distance, whose float kernels return NaN when the squared length leaves the
  // float range: inner product traits, equal to cosine distance for unit vectors. Chunks built
  // from float vectors scaled to unit length use them, see VectorLSMChunkPB::vectors_normalized.
  // Queries are then always normalized.
  VectorIndexTraits normalized_vector_index_traits;

  // Normalize inserted vectors and build new chunks with normalized_vector_index_traits, when set.
  bool normalize_vectors = false;
};

YB_DEFINE_ENUM(CompactionType, (kBackground)(kManual));

template<IndexableVectorType VectorType,
         ValidDistanceResultType DistanceResultType>
class VectorLSM {
 public:
  using DistanceResult = DistanceResultType;
  using Vector = VectorType;
  using VectorWithDistance = vector_index::VectorWithDistance<DistanceResult>;
  using Options = VectorLSMOptions<Vector, DistanceResult>;
  using VectorIndexTraits = typename Options::VectorIndexTraits;
  using VectorIndex = VectorIndexIf<Vector, DistanceResult>;
  using VectorIndexPtr = VectorIndexIfPtr<Vector, DistanceResult>;
  // Pair of the saved chunk file metadata and the (possibly reopened) index, as
  // produced by SaveIndexToFile.
  using SaveIndexToFileResult = std::pair<VectorLSMFileMetaDataPtr, VectorIndexPtr>;
  using SearchResults = typename VectorIndex::SearchResult;
  using InsertEntry = VectorLSMInsertEntry<Vector>;
  using InsertEntries = std::vector<InsertEntry>;

  VectorLSM();
  ~VectorLSM();

  Status Open(Options options);
  // Stops the LSM without waiting: its inserts skip the vectors they have not inserted yet, and it
  // saves no more chunks. Destroy waits for the tasks still using it and deletes its storage.
  void StartDestroy();
  Status Destroy();
  Status CreateCheckpoint(const std::string& out);

  // Computes the requested frontiers atomically under the LSM lock so the flushed and in-memory
  // views are mutually consistent.
  storage::FrontierInfo GetFrontiers(storage::FrontierKinds kinds);
  storage::UserFrontierPtr GetFlushedFrontier();
  // Returns the (smallest, largest) frontiers over the in-memory state that has not been flushed
  // to disk yet (the mutable chunk and immutable chunks not yet in the manifest).
  storage::UserFrontierRange GetInMemoryFrontiers();
  // With include_without_entries, a mutable chunk with only frontiers, e.g. of empty inserts, has
  // new data too.
  storage::FlushAbility GetFlushAbility(
      storage::IncludeMemTableWithoutEntries include_without_entries);

  // Returns terminal failure without waiting for in-flight saves.
  Status GetFlushStatus() const;

  Status Insert(std::vector<InsertEntry> entries, const VectorLSMInsertContext& context);

  // Records `frontiers` as flushed without a chunk file, when nothing is unflushed: the mutable
  // chunk has no entries, deletions or frontiers, and every chunk is in the manifest. Returns false
  // when skipped.
  Result<bool> AdvanceFlushedFrontier(const storage::UserFrontiers& frontiers);

  // Applies `modify` to the frontiers of every chunk, and saves them as a single reset update in a
  // new manifest file. Unlike adding a chunk, this can move the flushed frontier backwards. Fails
  // when anything is unflushed. The caller keeps compactions off, so no compaction output can
  // bring back frontiers computed before the change.
  Status ModifyChunkFrontiers(const FrontiersModifier& modify);

  // Returns an estimate, derived from the underlying vector index implementation, of the number
  // of vectors that fit into the specified byte budget.
  size_t EstimateNumVectorsForBytes(size_t bytes_limit) const;

  // Capacity of a new mutable chunk when the insert does not specify one. Controlled by runtime
  // gflags, so a change applies from the next chunk. Returns 0 when the gflags are 0.
  size_t DefaultChunkCapacity() const;

  Result<SearchResults> Search(const Vector& query_vector, const SearchOptions& options) const;

  // Returns a lookup of the deletions of all chunks, for one search.
  VectorLSMDeletionsLookup DeletionsLookup() const EXCLUDES(mutex_);

  // Returns a lower bound of the write times of the vectors in all chunks, kMin when unknown,
  // invalid without vectors. Could be above the write time of a dead vector, see
  // VectorLSMMergeFilter::MinKeptVectorHybridTime.
  HybridTime MinVectorHybridTime() const EXCLUDES(mutex_);

  Result<size_t> TotalEntries() const;

  // Returns the indexes of the chunks in the manifest, keeping them alive even if compacted away
  // meanwhile. Such chunks accept no inserts, so they can be iterated. Flush and WaitForFlush
  // first to cover every vector inserted before the call.
  Result<std::vector<VectorIndexPtr>> ManifestIndexes() const EXCLUDES(mutex_);

  Status Flush(bool wait);
  // Waits for insert tasks already allocated when the wait started (including those that raced
  // onto a new chunk after DoFlush), then drains the flush queue. A waited insert can RollChunk
  // and re-fill the queue. Leftover in-memory entries are not flushed here; CreateSplitChildTablet
  // issues a second vector Flush before CreateCheckpoint. Inserts that allocate after the epoch
  // advances are not waited, so continuous ingest cannot stall this.
  Status WaitForFlush();

  // The non-blocking counterpart of Flush(false) followed by WaitForFlush, for an operation that
  // waits for the index under the Raft lock and can be postponed instead: StartFlushDrain starts
  // the flush and advances the insert epoch. FlushDrained returns whether no insert task of an
  // older epoch is left and the flush queue is empty. Like WaitForFlush, it is not exact: it also
  // covers inserts and chunks queued after StartFlushDrain, e.g. by a backfill, and tasks of epochs
  // that other flushes advanced since. So it can return false for longer than needed, and the
  // operation's own flush is left with little to wait for. Does not block.
  // An operation that discards the storage passes FlushMutableChunk::kFalse: the drain then waits
  // for the queued inserts, but saves no new chunk.
  void StartFlushDrain(FlushMutableChunk flush);
  bool FlushDrained();

  // Vector LSM starts with background compactions disabled, they must be enabled explicitly
  // to prevent running compactions too early when some infrastructure is still initializing.
  void EnableAutoCompactions();

  // Force chunks compaction. Flush does not happen.
  Status Compact(bool wait = false);
  Status WaitForCompaction();

  void StartShutdown();
  void CompleteShutdown();
  bool IsShuttingDown() const;

  // Whether the insert tasks of inserts that do not wait for free tasks, i.e. of applied writes,
  // reached vector_index_insert_tasks_soft_limit_percentage of vector_index_max_insert_tasks.
  bool InsertTasksSoftLimitReached() const;

  // Makes every insert wait for free insert tasks, as if
  // VectorLSMInsertContext::wait_for_free_tasks were set. For tablet bootstrap, whose replayed
  // writes do not run under the Raft lock.
  void SetInsertsWaitForFreeTasks(WaitForFreeTasks value);

  size_t NumImmutableChunks() const EXCLUDES(mutex_);
  size_t NumSavedImmutableChunks() const EXCLUDES(mutex_);

  // Returns the total size in bytes of the immutable chunk files currently on disk.
  uint64_t OnDiskSize() const EXCLUDES(mutex_);

  // Returns the minimum serial_no among manifested chunks that have actual data (file != null).
  // Returns std::nullopt if there are no data chunks.
  std::optional<uint64_t> MinSerialNo() const EXCLUDES(mutex_);

  // Returns the serial_no that was assigned to the most recently created chunk.
  // New chunks will get serial_no > this value.
  uint64_t LastSerialNo() const EXCLUDES(mutex_);

  Env* TEST_GetEnv() const;
  bool TEST_HasBackgroundInserts() const;
  size_t TEST_PendingSaveTasks() const;

  bool TEST_HasCompactions() const EXCLUDES(mutex_);
  size_t TEST_NextManifestFileNo() const EXCLUDES(mutex_);

  // Test helper method to get the size of the latest chunk (highest serial number).
  uint64_t TEST_LatestChunkSize() const;

  // Test helper method to get the file sizes of the latest chunk (highest serial number).
  VectorLSMChunkFileSizes TEST_LatestChunkFileSizes() const EXCLUDES(mutex_);

  DistanceResult Distance(const Vector& lhs, const Vector& rhs) const;

  // Utility method to correctly prepare Status instance in case of shutting down.
  Status DoCheckRunning(const char* file_name, int line_number) const EXCLUDES(mutex_);

  const std::string& LogPrefix() const {
    return options_.log_prefix;
  }

  const std::string& StorageDir() const {
    return options_.storage_dir;
  }

  VectorLSMMetrics& metrics() const {
    return *DCHECK_NOTNULL(metrics_.get());
  }

  struct MutableChunk;
  using  MutableChunkPtr = std::shared_ptr<MutableChunk>;

 private:
  using InsertRegistry = VectorLSMInsertRegistry<Vector, DistanceResult>;
  using MergeRegistry = VectorLSMMergeRegistry<Vector, DistanceResult>;

  struct ImmutableChunk;
  using  ImmutableChunkPtr  = std::shared_ptr<ImmutableChunk>;
  using  ImmutableChunkPtrs = std::vector<ImmutableChunkPtr>;

  class  CompactionScope;
  struct CompactionContext;
  struct CompactionChunkState;
  class  CompactionDeletions;
  class  CompactionTask;
  using  CompactionTaskPtr = std::unique_ptr<CompactionTask>;

  class MergingIterator;
  class Merger;

  friend struct MutableChunk;

  // Saves the current mutable chunk to disk and creates a new one.
  Status RollChunk(size_t num_entries, const VectorLSMInsertContext& context) REQUIRES(mutex_);
  Status DoFlush(std::promise<Status>* promise) REQUIRES(mutex_);
  void WaitForUpdatesQueueEmpty() EXCLUDES(mutex_);
  bool FlushesRetiredUnlocked() const REQUIRES(mutex_);

  // StartDestroy cancels the registries. A destroyed LSM saves no chunks.
  bool IsDestroyed() const;

  // Whether vectors are normalized before they are inserted, see Options::normalize_vectors.
  VectorsNormalized NormalizesVectors() const {
    return VectorsNormalized(options_.normalized_vector_index_traits && options_.normalize_vectors);
  }

  // Whether queries are normalized, see Options::normalized_vector_index_traits.
  bool NormalizesQueries() const {
    return options_.normalized_vector_index_traits != nullptr;
  }

  // The traits of the chunks this LSM creates.
  const VectorIndexTraits& NewChunkTraits() const;

  // Normalizes the vector when NormalizesVectors().
  void PrepareVector(Vector& vector) const;

  // NormalizeVector for float vectors. VectorLSM is also instantiated for uint8 vectors, which Open
  // does not let normalize.
  static void Normalize(Vector& vector);

  // Returns vector, or its normalized copy in buffer when NormalizesQueries().
  const Vector& PreparedVector(const Vector& vector, Vector& buffer) const;

  // Releases a hold added by Insert, see VectorLSMInsertContext::chunk_holds.
  void ReleaseChunkHold(MutableChunk& chunk);

  // The caller increments pending_save_tasks_ when it schedules the save; SaveChunk retires it.
  void SaveChunk(const ImmutableChunkPtr& chunk) EXCLUDES(mutex_);
  void CheckFailure(const Status& status) EXCLUDES(mutex_);
  void RecordFailureUnlocked(const Status& status) REQUIRES(mutex_);
  // Completes the flush waiters of the chunks in updates_queue_ with status.
  void ReleaseFlushWaitersUnlocked(const Status& status) REQUIRES(mutex_);

  // Actual implementation for SaveChunk, to have ability simply return Status in case of failure.
  Status DoSaveChunk(const ImmutableChunkPtr& chunk) EXCLUDES(mutex_);

  Result<SaveIndexToFileResult> SaveIndexToFile(VectorIndex& index, uint64_t serial_no);

  // The argument `chunk` must be the very first chunk from `updates_queue_`.
  Status UpdateManifest(
      WritableFile& manifest_file, ImmutableChunkPtr chunk, bool schedule_compaction)
      EXCLUDES(mutex_);
  Status AddChunkToManifest(WritableFile& manifest_file, ImmutableChunk& chunk);

  // Adds chunk, then every chunk on disk after it, to the manifest, and releases the manifest once
  // no chunk is left. Keeps the manifest acquired on failure.
  Status AddOnDiskChunksToManifest(WritableFile& manifest_file, ImmutableChunkPtr chunk)
      EXCLUDES(mutex_);

  // Marks chunk, whose manifest update was just written, as in the manifest, and merges it into
  // the chunk before it as MergeFrontiersOnlyChunks does. Returns true when the manifest holds
  // vector_index_max_manifest_updates updates since its last reset.
  [[nodiscard]] bool MarkChunkInManifest(const ImmutableChunkPtr& chunk) EXCLUDES(mutex_);

  // The next chunk on disk to add to the manifest. Releases the manifest when there is none.
  ImmutableChunkPtr NextChunkToManifest() EXCLUDES(mutex_);

  // The first chunk of updates_queue_, when it is on disk and waits for its manifest update.
  ImmutableChunkPtr OnDiskChunkToManifest() const REQUIRES(mutex_);

  // Replaces chunk, just added to the manifest, and the chunk before it with one chunk, when both
  // are frontiers only and ready for compaction. Their manifest records stay, and Open collapses
  // them the same way.
  void MergeFrontiersOnlyChunks(const ImmutableChunkPtr& chunk) REQUIRES(mutex_);

  // Rewrites the manifest as a single reset update of the chunks in it, in a new file, and returns
  // that file. Requires the manifest to be acquired.
  Result<WritableFile*> RewriteManifest() EXCLUDES(mutex_);

  bool ManifestAcquired() EXCLUDES(mutex_);
  Status AcquireManifest() EXCLUDES(mutex_);
  void ReleaseManifest() EXCLUDES(mutex_);
  void ReleaseManifestUnlocked() REQUIRES(mutex_);
  Result<WritableFile*> RollManifest() REQUIRES(mutex_);

  Result<VectorLSMChunkFileSizes> GetChunkFileSize(uint64_t serial_no) const;

  // Creates a vector index sized for exactly `capacity` vectors -- the backend may round that up,
  // but this method never does. Sizing is the caller's decision: a compaction output chunk
  // is sized by its mem-store budget, a mutable chunk by CreateNewMutableChunk.
  Result<VectorIndexPtr> CreateVectorIndex(
      size_t capacity, rocksdb::Cache::ReservationMode reservation_mode) const;

  // Creates a mutable chunk for an insert of `num_entries` vectors. Its capacity is the context's
  // chunk_size when the insert specifies one, as backfill does, otherwise DefaultChunkCapacity();
  // a larger batch gets a chunk of its own size.
  Status CreateNewMutableChunk(
      size_t num_entries, const VectorLSMInsertContext& context) REQUIRES(mutex_);

  // Whether the mutable chunk has entries or deletions, or with include_without_entries only
  // frontiers, e.g. of empty inserts.
  bool MutableChunkHasNewData(storage::IncludeMemTableWithoutEntries include_without_entries) const
      REQUIRES(mutex_);

  struct ChunkIndex {
    VectorIndexPtr index;
    // See VectorLSMChunkPB::hybrid_time_filter, invalid when not set.
    HybridTime hybrid_time_filter = HybridTime::kInvalid;
  };

  Result<std::vector<ChunkIndex>> AllIndexes() const EXCLUDES(mutex_);

  // Creates new file metadata for the vector index file and attaches to the one.
  VectorLSMFileMetaDataPtr CreateVectorLSMFileMetaData(
      VectorIndex& index, uint64_t serial_no, const VectorLSMChunkFileSizes& sizes);

  uint64_t NextSerialNo() EXCLUDES(mutex_);

  // Returns compaction scope with a continuous subset of immutable chunks, which consists of
  // first N manifested chunks starting from the very first one (chunk N+1 is not manifested).
  // The flushes and the current manifest updates are not stopped, which means other newer chunks
  // could become manifested while the full compaction is happening, which means it is not allowed
  // to keep iterators to the selected range as they could become invalidated.
  CompactionScope PickChunksForFullCompaction() const EXCLUDES(mutex_);

  // Return the scope for [begin_idx, end_idx), the chunks must be ready for the compaction.
  CompactionScope PickChunksReadyForCompaction(
      size_t begin_idx, size_t end_idx, const std::string& reason) const REQUIRES_SHARED(mutex_);

  // Looks at overall size amplification. If size amplification exceeds the configured value, then
  // does a compaction on the longest span of candidate chunks ending at the earliest chunk.
  CompactionScope PickChunksBySizeAmplification() const REQUIRES_SHARED(mutex_);

  // Considers compaction files based on their size differences with the next file in time order.
  CompactionScope PickChunksBySizeRatio() const REQUIRES_SHARED(mutex_);

  // Returns compaction scope with a continuos subset of immutable chunks picked for a compaction
  // based either on size amplification or size ratio approaches.
  CompactionScope PickChunksForCompaction(CompactionType type) const
      EXCLUDES(mutex_, pick_chunks_mutex_);

  // Reads what a compaction of input_chunks needs from the chunks.
  CompactionChunkState GetCompactionChunkState(const ImmutableChunkPtrs& input_chunks) const
      EXCLUDES(mutex_);

  // Returns the deletions a compaction of input_chunks removes vectors by, and the deletions of
  // input_chunks its output keeps.
  Result<CompactionDeletions> CollectCompactionDeletions(const ImmutableChunkPtrs& input_chunks)
      EXCLUDES(mutex_);

  // Returns new chunk(s) produced by compacting input chunks; every chunk is saved to a disk.
  // The suspender (may be null) lets the long-running merge yield its priority thread pool worker
  // to higher priority tasks (e.g. flushes) instead of holding it for the whole compaction.
  Result<ImmutableChunkPtrs> DoCompactChunks(
      CompactionContext& context, const ImmutableChunkPtrs& input_chunks,
      PriorityThreadPoolSuspender* suspender);

  Status DoCompact(
      CompactionContext& context, CompactionScope&& scope,
      PriorityThreadPoolSuspender* suspender) EXCLUDES(mutex_);

  void ScheduleBackgroundCompaction(CompactionTask* task) EXCLUDES(mutex_);

  // Retires finished_task (if any) and registers its successor background compaction task under a
  // single lock acquisition. Returns the registered task to be submitted, a null task if no
  // background compaction is needed, or a non-OK status if the VectorLSM is shutting down.
  Result<CompactionTaskPtr> CreateBackgroundCompactionTask(CompactionTask* finished_task)
      EXCLUDES(compaction_tasks_mutex_);

  // Creates compaction task and tries to submit it to the thread pool. Triggers callback only if
  // compaction task has been successfully submitted.
  Status ScheduleManualCompaction(StdStatusCallback callback) EXCLUDES(mutex_);

  Result<CompactionTaskPtr> RegisterManualCompaction(StdStatusCallback callback) EXCLUDES(mutex_);

  void Deregister(CompactionTask& task) EXCLUDES(compaction_tasks_mutex_);
  void RemoveTaskUnlocked(CompactionTask& task) REQUIRES(compaction_tasks_mutex_);
  Status RegisterUnlocked(CompactionTask& task) REQUIRES(compaction_tasks_mutex_);

  // Requirement: tasks must be registered.
  Status SubmitTask(CompactionTaskPtr task);

  template<typename Lock>
  void WaitForCompactionTasksDone(Lock& lock, bool wait_for_no_pending_manual = false)
      REQUIRES(compaction_tasks_mutex_);

  Status TEST_SkipManifestUpdateDuringShutdown() REQUIRES(mutex_);

  Options options_;
  Env* const env_;

  mutable rw_spinlock mutex_;

  // Serializes compaction pickers; taken before mutex_.
  mutable std::mutex pick_chunks_mutex_;

  uint64_t last_serial_no_ GUARDED_BY(mutex_) = 0;
  std::shared_ptr<MutableChunk> mutable_chunk_ GUARDED_BY(mutex_);

  // Immutable chunks are sorted by order_no and this order must be kept in case of collection
  // modifications (e.g. due to merging of chunks). order_no is used to manifest flushed and
  // compacted chunks in the correct order; it is not required to be unique.
  ImmutableChunkPtrs immutable_chunks_ GUARDED_BY(mutex_);

  std::shared_ptr<InsertRegistry> insert_registry_;
  std::shared_ptr<MergeRegistry> merge_registry_;

  // May be changed if new manifest file is created (due to absence or compaction).
  size_t next_manifest_file_no_ = 0;
  std::unique_ptr<WritableFile> manifest_file_ GUARDED_BY(mutex_);
  // The updates in the manifest since its last reset.
  size_t num_manifest_updates_ GUARDED_BY(mutex_) = 0;
  // TODO(vector_index): maybe replace writing_manifest_ with a mutex-like object.
  bool writing_manifest_ GUARDED_BY(mutex_) = false;
  std::condition_variable_any writing_manifest_done_cv_;

  ShutdownController shutdown_controller_;

  // The map contains only chunks being saved, i.e. chunks in kInMemory and kOnDisk states -- this
  // invariant must be kept. The value of order_no is used as key in this map.
  std::map<size_t, ImmutableChunkPtr> updates_queue_ GUARDED_BY(mutex_);
  std::condition_variable_any updates_queue_empty_cv_;
  // Includes queued saves and saves waiting for inserts. Manifest failure can leave entries in
  // updates_queue_ permanently, so error-path retirement cannot use queue emptiness alone.
  size_t pending_save_tasks_ GUARDED_BY(mutex_) = 0;

  mutable rw_spinlock compaction_tasks_mutex_;
  std::condition_variable_any compaction_tasks_cv_;
  std::unordered_set<CompactionTask*> compaction_tasks_ GUARDED_BY(compaction_tasks_mutex_);
  std::atomic<bool> auto_compactions_enabled_ = false;
  std::atomic<bool> inserts_wait_for_free_tasks_ = false;

  // Used to inform background compactions that there's a manual compaction task which is
  // waiting for background compactions completion and prevents new background compactions.
  bool has_pending_manual_compaction_ GUARDED_BY(compaction_tasks_mutex_) = false;

  std::shared_ptr<VectorLSMFileRemover> obsolete_files_remover_;

  // Set via RecordFailureUnlocked to complete synchronous waiters. Must be copied, not moved,
  // when returned: retirement and subsequent calls rely on this error.
  Status failed_status_ GUARDED_BY(mutex_);

  std::unique_ptr<VectorLSMMetrics> metrics_;
};

template<ValidDistanceResultType DistanceResult>
void MergeChunkResults(
    std::vector<VectorWithDistance<DistanceResult>>& combined_results,
    std::vector<VectorWithDistance<DistanceResult>>& chunk_results,
    size_t max_num_results);

// Resolves max mem-store size for a Vector LSM compaction output chunk. Returns 0 for no limit.
size_t TEST_GetCompactionChunkMaxMemStoreBytes(size_t block_cache_capacity);

}  // namespace yb::vector_index
