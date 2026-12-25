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

#include <mutex>
#include <optional>
#include <span>

#include "yb/common/column_id.h"
#include "yb/common/doc_hybrid_time.h"
#include "yb/common/entity_ids_types.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/hnsw/hnsw_fwd.h"

#include "yb/qlexpr/qlexpr_fwd.h"

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/rocksdb_fwd.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/storage/storage_types.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/util/kv_util.h"
#include "yb/util/lw_function.h"
#include "yb/util/metrics.h"
#include "yb/util/status.h"
#include "yb/util/strongly_typed_bool.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/vector_lsm_deletions.h"

namespace yb {

class Env;
class PriorityThreadPool;

} // namespace yb

namespace yb::docdb {

using EncodedDistance = uint64_t;

// Whether the indexed table writes the vector reverse mapping, see
// TablePropertiesPB::skip_vector_reverse_mapping.
YB_STRONGLY_TYPED_BOOL(TableWritesReverseMapping);

struct DocVectorIndexSearchResultEntry {
  EncodedDistance encoded_distance;
  KeyBuffer key;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(encoded_distance, key);
  }
};

using DocVectorIndexSearchResultEntries = std::vector<DocVectorIndexSearchResultEntry>;

struct DocVectorIndexEntry {
  vector_index::VectorId vector_id;

  // The vector in the YSQL encoding, as stored by the index, see DocVectorIndex::VectorMatches.
  Slice vector;

  // Empty when the index stores no payloads, see DocVectorIndex::StoresPayload.
  Slice payload;
};

using DocVectorIndexEntryCallback = LWFunction<Status(const DocVectorIndexEntry&)>;

// Read-only view of the index chunks in the manifest when the view was created, which accept no
// inserts. Flush and WaitForFlush the index first to cover every vector inserted before the view.
// The view keeps its chunks alive while it exists.
class DocVectorIndexView {
 public:
  virtual ~DocVectorIndexView() = default;

  virtual Status ForEachVector(const DocVectorIndexEntryCallback& callback) const = 0;

  // Number of vectors in the view, including the ones of deleted and updated rows that
  // compaction has not removed yet.
  virtual size_t NumVectors() const = 0;
};

using DocVectorIndexViewPtr = std::unique_ptr<DocVectorIndexView>;

struct DocVectorIndexSearchResult {
  bool could_have_more_data;
  DocVectorIndexSearchResultEntries entries;

  std::string ToString() const {
     return YB_STRUCT_TO_STRING((num_entries, AsString(entries.size())), could_have_more_data);
  }
};

// The in-place truncate of an indexed colocated table, at its table tombstone time. It deletes the
// vectors written at or below that time, see DocVectorIndexContext::IndexedTableTombstoneTime.
// Searches and vector compactions share it, so they agree on which vectors it deletes. Write ids
// are compared as a row read does: the rows an AFTER TRUNCATE trigger inserts have the hybrid time
// of the tombstone and higher write ids.
class VectorIndexTruncate {
 public:
  explicit VectorIndexTruncate(DocHybridTime time)
      : time_(time), encoded_time_(time), encoded_max_time_(time.hybrid_time(), kMaxWriteId) {}

  explicit operator bool() const {
    return time_.is_valid();
  }

  HybridTime hybrid_time() const {
    return time_.hybrid_time();
  }

  // Whether the vector written at write_time is deleted. False for an unknown write time.
  bool Deletes(DocHybridTime write_time) const {
    return *this && write_time.is_valid() && write_time <= time_;
  }

  bool Deletes(EncodedDocHybridTimeRef write_time) const {
    return *this && !write_time.empty() && write_time <= encoded_time_;
  }

  // Whether write_time is known and its hybrid time is above the one of the truncate.
  bool IsBefore(DocHybridTime write_time) const {
    return *this && write_time.is_valid() && write_time.hybrid_time() > hybrid_time();
  }

  bool IsBefore(EncodedDocHybridTimeRef write_time) const {
    return *this && !write_time.empty() && write_time > encoded_max_time_;
  }

 private:
  DocHybridTime time_;
  EncodedDocHybridTime encoded_time_;
  // Compares at or above every write at the hybrid time of time_.
  EncodedDocHybridTime encoded_max_time_;
};

// An entry of the vector reverse mapping, valid until the next fetch of its reader. Both fields are
// empty when there is no entry.
struct DocVectorIndexReverseMappingEntry {
  Slice value;
  // The time the entry was written at: the write time of its vector for a live entry, the deletion
  // time for a tombstone.
  EncodedDocHybridTimeRef write_time;

  explicit operator bool() const {
    return !write_time.empty();
  }
};

class DocVectorIndexReverseMappingReader {
 public:
  virtual ~DocVectorIndexReverseMappingReader() = default;

  // Returns the entry with the specified key, its value without DocHybridTime.
  virtual Result<DocVectorIndexReverseMappingEntry> FetchEntry(Slice key) = 0;

  // Returns the entry of the specified vector_id with the ybctid as its value. Returns an empty
  // entry if no ybctid is found or kTombstone corresponds to the specified vector_id.
  Result<DocVectorIndexReverseMappingEntry> FetchYbctidEntry(
      const vector_index::VectorId& vector_id);

  // Returns ybctid which corresponds to the specified vector_id, see FetchYbctidEntry.
  Result<Slice> FetchYbctid(const vector_index::VectorId& vector_id) {
    return VERIFY_RESULT(FetchYbctidEntry(vector_id)).value;
  }

  // Read restart data for entries the fetches observed in the uncertainty window, see
  // IntentAwareIterator::GetReadRestartData.
  virtual Result<ReadRestartData> GetReadRestartData() const = 0;
};

using DocVectorIndexReverseMappingReaderPtr = std::unique_ptr<DocVectorIndexReverseMappingReader>;

class DocVectorIndexContext {
 public:
  virtual ~DocVectorIndexContext() = default;
  virtual Result<DocVectorIndexReverseMappingReaderPtr> CreateReverseMappingReader(
      const ReadHybridTime& read_ht, DocDBStatistics* statistics) const = 0;

  // Bounds of the keys served by the tablet. Initialized only for a tablet created by a split.
  virtual const KeyBounds& key_bounds() const = 0;

  // Blocks until the WAL entry with op_id is durable, see VectorLSMOptions::wait_frontier_durable.
  virtual void WaitWalDurable(const OpId& op_id) const = 0;

  // Blocks until the WAL entries of everything applied to the regular DB so far are durable.
  virtual Status WaitAppliedWalDurable() const = 0;

  // See VectorLSMOptions::deletions_cutoff.
  virtual Result<HybridTime> DeletionsCutoff() const = 0;

  // Returns the time of the table tombstone of the indexed table visible at read_ht, invalid when
  // there is none. An in-place truncate of a colocated table writes it, and no vector deletions or
  // reverse mapping tombstones, so it deletes the vectors written at or below its time. Not cached,
  // unlike YQLStorageIf::GetTableTombstoneTime of the searches: compactions read it at the cutoff.
  virtual Result<DocHybridTime> IndexedTableTombstoneTime(const ReadHybridTime& read_ht) const = 0;
};

using DocVectorIndexContextPtr = std::unique_ptr<DocVectorIndexContext>;

struct DocVectorIndexMetrics {
  explicit DocVectorIndexMetrics(const MetricEntityPtr& metric_entity);

  EventStatsPtr convert_us;
  EventStatsPtr filter_checked;
  EventStatsPtr filter_accepted;
  EventStatsPtr filter_removed;
  EventStatsPtr filter_read_rows;
  EventStatsPtr read_data_us;
  EventStatsPtr read_intents_us;
  EventStatsPtr merge_us;
  EventStatsPtr found_intents;
  EventStatsPtr result_size;
  CounterPtr backfill_inserted_entries;
};

struct InsertOptions {
  const storage::UserFrontiers* frontiers = nullptr;
  size_t chunk_size = 0;
  rocksdb::Cache::ReservationMode reservation_mode =
      rocksdb::Cache::ReservationMode::kAlways;
  // See vector_index::VectorLSMInsertContext::chunk_holds.
  vector_index::VectorLSMChunkHolds* chunk_holds = nullptr;
  // See vector_index::VectorLSMInsertContext::deletions.
  std::span<const vector_index::VectorLSMDeletion> deletions = {};
  // The write times of the entries are hybrid times of an xCluster source, while the deletions are
  // at local ones, so they give no VectorLSMInsertContext::min_vector_hybrid_time.
  bool source_write_times = false;
  // See vector_index::VectorLSMInsertContext::wait_for_free_tasks.
  vector_index::WaitForFreeTasks wait_for_free_tasks = vector_index::WaitForFreeTasks::kFalse;
};

// Vectors collected for one DocVectorIndex::Insert, created by DocVectorIndex::CreateInsertBatch.
// Decodes each vector as it is added, so the encoded value is not kept.
class DocVectorIndexInsertBatch {
 public:
  virtual ~DocVectorIndexInsertBatch() = default;

  // value is the encoded vector, see dockv::EncodedDocVectorValue.
  // ybctid of the row that contains the vector goes into the payload attached to the vector in the
  // chunk when the index stores payloads, so search can resolve rows without reading the reverse
  // mapping, see DocVectorIndex::StoresPayload.
  // write_time is the hybrid time at or after which the row is visible, and the write id that
  // orders the writes of a batch at it. Goes into the payload with the ybctid, so a search can tell
  // whether the vector is visible at its read time.
  // Ineligible vectors are skipped, see DocVectorIndex::IsEligibleVector.
  virtual Status Add(Slice value, Slice ybctid, DocHybridTime write_time) = 0;
};

class DocVectorIndex {
 public:
  virtual ~DocVectorIndex() = default;

  virtual const TableId& table_id() const = 0;
  virtual const TableId& indexed_table_id() const = 0;
  virtual Slice indexed_table_key_prefix() const = 0;
  virtual ColumnId column_id() const = 0;
  virtual const PgVectorIdxOptionsPB& options() const = 0;
  virtual const std::string& path() const = 0;
  virtual HybridTime hybrid_time() const = 0;
  virtual uint64_t split_generation() const = 0;
  virtual const DocVectorIndexContext& context() const = 0;
  virtual const DocVectorIndexMetrics& metrics() const = 0;

  // Whether a payload is attached to every vector in the index chunks. The payload carries the
  // ybctid, so search resolves rows without the reverse mapping. Fixed when the index is created,
  // see PgVectorIdxOptionsPB::store_payload, and always true when the indexed table writes no
  // reverse mapping, which leaves the payload as the only way to resolve a row.
  virtual bool StoresPayload() const = 0;

  // Whether the indexed table writes the reverse mapping, see TableWritesReverseMapping.
  virtual bool HasReverseMapping() const = 0;

  // The deletions of the index, see vector_index::VectorLSM::DeletionsLookup. Only the indexes of
  // tables which write no reverse mapping have them.
  virtual std::optional<vector_index::VectorLSMDeletionsLookup> DeletionsLookup() const = 0;

  // See vector_index::VectorLSM::MinVectorHybridTime.
  virtual HybridTime MinVectorHybridTime() const = 0;

  // Whether the vector with the specified value is eligible for the index, see
  // DocVectorIndexInsertBatch::Add. Ineligible vectors are not added to the index. E.g. a zero
  // vector is not eligible for a cosine index, as the cosine distance to it is not defined.
  virtual Result<bool> IsEligibleVector(Slice value) const = 0;

  virtual Result<DocVectorIndexViewPtr> CreateImmutableView() = 0;

  virtual DocVectorIndexInsertBatchPtr CreateInsertBatch() const = 0;

  // Inserts the vectors of a batch created by CreateInsertBatch of this index, consuming them.
  // Returns the number of inserted entries, ineligible vectors are skipped.
  virtual Result<size_t> Insert(
      DocVectorIndexInsertBatch&& batch, const InsertOptions& options) = 0;

  // Returns an estimate, derived from the underlying vector index implementation, of the number
  // of vectors that fit into the specified byte budget. Used to size new chunks based on memory
  // rather than vector count.
  virtual size_t EstimateNumVectorsForBytes(size_t bytes_limit) const = 0;

  // Capacity of a new mutable chunk when the insert does not specify one.
  virtual size_t DefaultChunkCapacity() const = 0;

  // options.tenant is the tenant of the query, see PgVectorReadOptionsPB::tenant. An index with
  // tenants searches only the tenant of the query, and fails when the query has none.
  // Also returns the vectors tied in distance with the last of options.max_num_results vectors, up
  // to vector_index_max_extra_tied_results of them.
  // reverse_mapping_reader resolves the ybctids of the found vectors, and is null when the index
  // stores payloads, see StoresPayload.
  virtual Result<DocVectorIndexSearchResult> Search(
      Slice vector, const vector_index::SearchOptions& options, bool could_have_missing_entries,
      DocVectorIndexReverseMappingReader* reverse_mapping_reader) = 0;
  virtual Result<EncodedDistance> Distance(Slice lhs, Slice rhs) = 0;

  // Whether index_vector, from DocVectorIndexEntry::vector, is what the index stores for
  // row_vector, EncodedDocVectorValue::data of the row.
  virtual Result<bool> VectorMatches(Slice row_vector, Slice index_vector) const = 0;
  virtual void EnableAutoCompactions() = 0;
  virtual Status Compact() = 0;
  virtual Status WaitForCompaction() = 0;
  virtual Status Flush() = 0;
  virtual Status WaitForFlush() = 0;

  // Persists `frontier` as part of the flushed state without inserting any vector. Stamps an OpId
  // on an index that is known to reflect everything up to it, but cannot reach it by flushing,
  // because a truncate or a restore replaced its storage.
  //
  // With kUpdate, the stamp only moves the flushed OpId forward: the flushed frontier is the
  // maximum over the index chunks. That covers a truncate and a restore within the same Raft group,
  // whose chunks carry lower OpIds. kForce first sets the OpId of every chunk to the one of
  // `frontier`, for a restore whose chunks carry OpIds of another Raft group, which can be higher.
  // It flushes the index first and needs compactions off, as right after a restore.
  //
  // Each stamp flushes a frontiers only chunk and waits for it, so it is reserved for storage
  // replacement and not used to advance an idle index.
  virtual Status ModifyFlushedFrontier(
      const ConsensusFrontier& frontier, rocksdb::FrontierModificationMode mode) = 0;

  // Advances the flushed OpId of an index that holds nothing unflushed, without a flush, so it can
  // be used to advance an idle index. Returns false when the index has unflushed data, frontiers
  // of empty inserts included.
  virtual Result<bool> AdvanceFlushedOpId(const OpId& op_id) = 0;

  // Computes the requested frontiers (flushed and/or in-memory) atomically, so the views are
  // mutually consistent. This is the single primitive subclasses override; the accessors below are
  // expressed in terms of it.
  virtual storage::FrontierInfo GetFrontiers(storage::FrontierKinds kinds) = 0;

  docdb::ConsensusFrontierPtr GetFlushedFrontier();

  // Returns the (smallest, largest) frontiers of the in-memory (not yet flushed) state. The
  // smallest frontier is used to determine how much of the index is durably flushed.
  storage::UserFrontierRange GetInMemoryFrontiers();
  storage::UserFrontierPtr GetInMemoryFrontier(storage::UpdateUserValueType type);

  virtual storage::FlushAbility GetFlushAbility(
      storage::IncludeMemTableWithoutEntries include_without_entries) = 0;

  // Returns terminal failure without waiting for in-flight saves.
  virtual Status GetFlushStatus() const = 0;
  virtual Status CreateCheckpoint(const std::string& out) = 0;
  virtual const std::string& ToString() const = 0;
  // See VectorLSM::StartDestroy.
  virtual void StartDestroy() = 0;
  virtual Status Destroy() = 0;
  virtual Result<size_t> TotalEntries() const = 0;

  // Returns the total size in bytes occupied by this vector index on disk.
  virtual uint64_t OnDiskSize() const = 0;

  virtual void StartShutdown() = 0;
  virtual void CompleteShutdown() = 0;

  // See VectorLSM::InsertTasksSoftLimitReached.
  virtual bool InsertTasksSoftLimitReached() const = 0;

  // See VectorLSM::SetInsertsWaitForFreeTasks.
  virtual void SetInsertsWaitForFreeTasks(vector_index::WaitForFreeTasks value) = 0;

  // See VectorLSM::StartFlushDrain and VectorLSM::FlushDrained.
  virtual void StartFlushDrain(vector_index::FlushMutableChunk flush) = 0;
  virtual bool FlushDrained() = 0;

  virtual bool TEST_HasBackgroundInserts() const = 0;
  virtual size_t TEST_NextManifestFileNo() const = 0;

  // Returns whether the backfill is done. If it isn't and the last attempt failed, returns that
  // error instead, so whoever waits for the backfill doesn't wait forever.
  Result<bool> BackfillDone() EXCLUDES(backfill_status_mutex_);
  void SetBackfillStatus(const Status& status) EXCLUDES(backfill_status_mutex_);

  // Rows committed after this hybrid time are not added to the index. Invalid while the index is
  // active. See tablet::TableInfo::vector_index_deactivated_ht.
  HybridTime deactivated_hybrid_time() const {
    return deactivated_hybrid_time_.load(std::memory_order_acquire);
  }

  bool IsDeactivated() const {
    return deactivated_hybrid_time().is_valid();
  }

  void SetDeactivatedHybridTime(HybridTime hybrid_time) {
    deactivated_hybrid_time_.store(hybrid_time, std::memory_order_release);
  }

  // Returns true if all inherited parent-tablet chunks have been compacted away.
  // Caches the true result; ComputeParentDataCompacted() is the uncached check.
  bool ParentDataCompacted() const;

  // Whether the row with the specified key belongs to the indexed table.
  bool IsIndexedTableKey(Slice key) const;

  // Writes reverse mapping for vector_id, see dockv::EncodedDocVectorValue::id.
  // kInvalidColumnId means legacy raw-ybctid format; otherwise V1 value format.
  static void ApplyReverseEntry(
      rocksdb::DirectWriteHandler& handler, Slice ybctid, Slice vector_id, DocHybridTime write_ht,
      ColumnId column_id = kInvalidColumnId, Slice table_key_prefix = {});

 private:
  virtual bool ComputeParentDataCompacted() const = 0;

  std::atomic<bool> backfill_done_cache_{false};
  mutable std::atomic<bool> parent_data_compacted_cache_{false};
  std::mutex backfill_status_mutex_;
  Status backfill_status_ GUARDED_BY(backfill_status_mutex_);
  std::atomic<HybridTime> deactivated_hybrid_time_{HybridTime()};
};

struct DocVectorIndexThreadPools {
  // Used for other tasks (for example some background cleaning up).
  rpc::ThreadPool* thread_pool;

  // Used for inserts/flushes.
  rpc::ThreadPool* insert_thread_pool;

  // Used for compactions.
  PriorityThreadPoolTokenPtr compaction_token;
};
using DocVectorIndexThreadPoolProvider = std::function<DocVectorIndexThreadPools()>;

// The counterpart of DocVectorIndex::ModifyFlushedFrontier with kForce for a vector index that is
// not open: sets the OpId of every chunk of the index stored in storage_dir to op_id, and adds a
// chunk without a file carrying it, see vector_index::VectorLSMMetadataModifyChunkFrontiers.
// Does nothing if storage_dir does not exist. Returns false if its manifest could not be loaded.
Result<bool> ForceVectorIndexStorageOpId(const std::string& storage_dir, const OpId& op_id);

// Doc vector index starts with background compactions disabled, they must be enabled explicitly:
// don't forget to call EnableAutoCompactions().
Result<DocVectorIndexPtr> CreateDocVectorIndex(
    const std::string& log_prefix,
    const std::string& storage_dir,
    const DocVectorIndexThreadPoolProvider& thread_pool_provider,
    Slice indexed_table_key_prefix,
    TableWritesReverseMapping table_writes_reverse_mapping,
    HybridTime hybrid_time,
    uint64_t split_generation,
    const qlexpr::IndexInfo& index_info,
    DocVectorIndexContextPtr vector_index_context,
    const hnsw::BlockCachePtr& block_cache,
    const MemTrackerPtr& mem_tracker,
    const MetricEntityPtr& metric_entity,
    const MemTrackerPtr& insert_queue_mem_tracker);

}  // namespace yb::docdb
