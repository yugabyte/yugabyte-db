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

#include "yb/tablet/tablet_vector_indexes.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>

#include <boost/container/small_vector.hpp>

#include "yb/common/read_hybrid_time.h"
#include "yb/common/wire_protocol.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/doc_rowwise_iterator.h"
#include "yb/docdb/doc_pgsql_scanspec.h"
#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/doc_reader.h"
#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/doc_vector_index_covered_columns.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_types.h"
#include "yb/docdb/docdb_util.h"
#include "yb/docdb/intent_aware_iterator.h"
#include "yb/docdb/key_bounds.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/doc_vector_id.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/pg_row.h"
#include "yb/dockv/reader_projection.h"

#include "yb/qlexpr/index.h"

#include "yb/rocksdb/write_batch.h"

#include "yb/rpc/thread_pool.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet.pb.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_retention_policy.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_metrics.h"
#include "yb/tablet/transaction_participant.h"
#include "yb/tablet/vector_index_checker.h"

#include "yb/util/operation_counter.h"
#include "yb/util/scope_exit.h"
#include "yb/util/shared_lock.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"

using namespace std::literals;
using namespace yb::size_literals;

DEFINE_test_flag(int32, sleep_before_vector_index_backfill_seconds, 0,
    "Sleep specified amount of seconds before doing vector index backfill.");

DEFINE_test_flag(bool, pause_vector_reverse_mapping_repair, false,
    "Hold the vector reverse mapping repair of a colocated table, see "
    "TableInfoPB::vector_reverse_mapping_repair_pending, before it starts.");

DEFINE_test_flag(bool, fail_vector_reverse_mapping_repair, false,
    "Make vector reverse mapping repairs fail with an injected error. Logged as a warning, not "
    "DFATAL.");

DEFINE_test_flag(bool, fail_vector_index_backfill, false,
    "Make vector index backfills fail with an injected error. Logged as a warning, not DFATAL.");

DEFINE_test_flag(int32, sleep_after_vector_index_backfill_chunk_ms, 0,
    "Sleep specified amount of milliseconds after flushing each vector index backfill chunk. "
    "Used to keep the backfill running long enough for a concurrent tablet split to be triggered.");

DEFINE_test_flag(bool, skip_flush_deactivated_vector_indexes, false,
    "Don't flush deactivated vector indexes, so their unflushed rows reach them after a restart "
    "only through bootstrap replay.");

DEFINE_RUNTIME_uint64(vector_index_backfill_single_chunk_size_bytes, 0,
    "If this flag is non zero, the vector index chunk created during backfill is sized so that "
    "the underlying HNSW index implementation is expected to consume at most this many bytes of "
    "memory for the chunk, not counting the payloads attached to the vectors. When this flag is "
    "non zero, the indexed table will be read twice, the first time to calculate the amount of "
    "entries in it (up to the computed limit) and then during backfill.");

DEFINE_RUNTIME_uint64(vector_index_backfill_max_batch_payload_bytes, 64_MB,
    "Vector index backfill inserts the collected rows into the index once their payloads, the "
    "ybctids and covered column values, reach this many bytes. 0 means no limit.");

DEFINE_RUNTIME_uint32(vector_index_backfill_retry_delay_ms, 5000,
    "Delay before retrying vector index backfills that were aborted because the tablet storages "
    "were being replaced, e.g. by a truncate or a restore.");

DECLARE_bool(backfill_index_check_snapshot_too_old);
DECLARE_bool(vector_index_include_into_post_split_compaction);

namespace yb::tablet {

namespace {

constexpr auto kInjectedBackfillFailure = "Injected vector index backfill failure";
constexpr auto kInjectedRepairFailure = "Injected vector reverse mapping repair failure";

class IndexReverseMappingReader : public docdb::DocVectorIndexReverseMappingReader {
 public:
  Status Init(
      const Tablet& tablet, const ReadHybridTime& read_ht, docdb::DocDBStatistics* statistics) {
    // Using non-blocking operation to avoid deadlock during shutdown. A compaction that gets
    // TryAgain here fails the index, so compactions must not start while operations are paused.
    rocksdb_op_ = tablet.CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
    RETURN_NOT_OK(rocksdb_op_);

    iter_holder_ = VERIFY_RESULT(
        tablet.vector_indexes().CreateVectorMetadataIterator(read_ht, statistics));
    key_bounds_ = &tablet.key_bounds();
    return Status::OK();
  }

  Result<docdb::DocVectorIndexReverseMappingEntry> FetchEntry(Slice key) override {
    // Past the key, the lookup would step over the entries the read does not see one at a time,
    // e.g. ones written after the read time, and a search looks up every candidate.
    upper_bound_.Clear();
    upper_bound_.AppendRawBytes(key);
    upper_bound_.AppendKeyEntryType(dockv::KeyEntryType::kMaxByte);
    docdb::IntentAwareIteratorUpperboundScope upper_bound_scope(
        upper_bound_.AsSlice(), iter_holder_.iter.get());
    auto* fetched = VERIFY_RESULT(iter_holder_.iter->FetchEntry(
        key, docdb::UpdateFilterKey::kFalse));
    if (!fetched) {
      return docdb::DocVectorIndexReverseMappingEntry{};
    }
    docdb::DocVectorIndexReverseMappingEntry result {
      .value = fetched->value,
      .write_time = fetched->write_time,
    };
    if (result.value.empty() || !key_bounds_->IsInitialized()) {
      return result;
    }

    auto decoded = VERIFY_RESULT(dockv::EncodedDocVectorMetaValue::Decode(result.value));
    if (decoded.IsTombstone()) {
      // TODO(vector_index): apply key bounds to tombstones the way VectorMetadataFilter does.
      // Until then keep the tombstone so merge/search still treat the mapping as present.
      return result;
    }

    // Colocated tablets are never split, so table_key_prefix must be empty.
    DCHECK(decoded.table_key_prefix.empty());

    return key_bounds_->IsWithinBounds(decoded.ybctid)
        ? result : docdb::DocVectorIndexReverseMappingEntry{};
  }

  Result<ReadRestartData> GetReadRestartData() const override {
    return iter_holder_.iter->GetReadRestartData();
  }

 private:
  ScopedRWOperation rocksdb_op_;
  dockv::KeyBytes upper_bound_;
  docdb::IntentAwareIteratorWithBounds iter_holder_;
  const docdb::KeyBounds* key_bounds_ = &docdb::KeyBounds::kNoBounds;
};

boost::container::small_vector<ColumnId, 8> IndexedColumns(
    ColumnId vector_column_id, const docdb::DocVectorIndexCoveredColumns* covered_columns) {
  boost::container::small_vector<ColumnId, 8> result = { vector_column_id };
  if (covered_columns) {
    result.insert(
        result.end(), covered_columns->column_ids().begin(), covered_columns->column_ids().end());
  }
  return result;
}

class IndexContext : public docdb::DocVectorIndexContext {
 public:
  IndexContext(
      Tablet& tablet, const TableInfo& indexed_table, ColumnId vector_column_id,
      docdb::DocVectorIndexCoveredColumnsPtr covered_columns)
      : tablet_(tablet),
        indexed_table_id_(indexed_table.table_id),
        covered_columns_(std::move(covered_columns)),
        projection_(
            indexed_table.schema(), IndexedColumns(vector_column_id, covered_columns_.get())),
        vector_column_idx_(projection_.ColumnIdxById(vector_column_id)) {
    if (covered_columns_) {
      for (auto column_id : covered_columns_->column_ids()) {
        covered_column_idxs_.push_back(projection_.ColumnIdxById(column_id));
      }
    }
    if (indexed_table.schema().has_colocation_id()) {
      table_tombstone_key_ = indexed_table.doc_read_context->table_key_prefix().ToBuffer();
    }
  }

  Result<docdb::DocVectorIndexReverseMappingReaderPtr> CreateReverseMappingReader(
      const ReadHybridTime& read_ht, docdb::DocDBStatistics* statistics) const override {
    auto reader = std::make_unique<IndexReverseMappingReader>();
    RETURN_NOT_OK(reader->Init(tablet_, read_ht, statistics));
    return reader;
  }

  const docdb::KeyBounds& key_bounds() const override {
    return tablet_.key_bounds();
  }

  void WaitWalDurable(const OpId& op_id) const override {
    tablet_.WaitWalDurable(op_id);
  }

  Status WaitAppliedWalDurable() const override {
    storage::UserFrontierPtr frontier;
    {
      auto scoped_operation = tablet_.CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
      RETURN_NOT_OK(scoped_operation);
      // The flushed entries are durable already, see Tablet::RegularDbFlushFilter.
      frontier = tablet_.regular_db()->GetInMemoryFrontier(storage::UpdateUserValueType::kLargest);
    }
    if (frontier) {
      tablet_.WaitWalDurable(down_cast<const docdb::ConsensusFrontier&>(*frontier).op_id());
    }
    return Status::OK();
  }

  // A deletion at or below the safe time is applied already. A transaction that is not applied yet
  // started above the min running hybrid time, so it commits, and so inserts and deletes vectors,
  // above it too. Below the history cutoff no read can see a deleted vector.
  // TODO(vector_index): on an xCluster target the cutoff and the deletions are at local hybrid
  // times, while the rows keep the hybrid times of the source, which reads compare against.
  Result<HybridTime> DeletionsCutoff() const override {
    auto result =
        tablet_.RetentionPolicy()->GetRetentionDirective().history_cutoff.primary_cutoff_ht;
    if (!result) {
      return HybridTime::kMin;
    }
    auto safe_time = tablet_.SafeTimeBelowRunningTransactions();
    if (!safe_time.ok()) {
      // Until the transactions are loaded.
      if (safe_time.status().IsTryAgain()) {
        return HybridTime::kMin;
      }
      return safe_time.status();
    }
    result.MakeAtMost(*safe_time);
    return result;
  }

  Result<DocHybridTime> IndexedTableTombstoneTime(const ReadHybridTime& read_ht) const override {
    if (table_tombstone_key_.empty()) {
      return DocHybridTime::kInvalid;
    }
    auto scoped_operation = tablet_.CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
    RETURN_NOT_OK(scoped_operation);
    docdb::ReadOperationData read_operation_data;
    RETURN_NOT_OK(tablet_.GetSafeTimeReadOperationData(read_ht, read_operation_data));
    return docdb::GetTableTombstoneTime(
        table_tombstone_key_, tablet_.doc_db(), TransactionOperationContext(), read_operation_data);
  }

  Result<RequestScope> CreateRequestScope() const {
    return tablet_.CreateRequestScope();
  }

  Result<docdb::DocRowwiseIteratorPtr> CreateIterator(
      HybridTime read_ht, std::optional<Slice> start_key) const {
    auto result = VERIFY_RESULT(tablet_.NewUninitializedDocRowIterator(
        projection_, ReadHybridTime::SingleTime(read_ht), indexed_table_id_));
    RETURN_NOT_OK(result->InitForTableType(
        TableType::PGSQL_TABLE_TYPE, start_key ? *start_key : Slice(), docdb::SkipSeek(!start_key),
        docdb::AddTablePrefixToKey::kTrue));
    return result;
  }

  // The vector column and the covered columns.
  const dockv::ReaderProjection& projection() const {
    return projection_;
  }

  // Index of the vector column in projection(), kNotFoundIndex when the column is missing from the
  // indexed table schema, see DoCreateIndex.
  size_t vector_column_idx() const {
    return vector_column_idx_;
  }

  // nullptr when the index has no covered columns.
  const docdb::DocVectorIndexCoveredColumns* covered_columns() const {
    return covered_columns_.get();
  }

  // Indexes of the covered columns in projection(), in DocVectorIndexCoveredColumns::column_ids
  // order.
  const boost::container::small_vector<size_t, 8>& covered_column_idxs() const {
    return covered_column_idxs_;
  }

 private:
  Tablet& tablet_;
  TableId indexed_table_id_;
  const docdb::DocVectorIndexCoveredColumnsPtr covered_columns_;
  dockv::ReaderProjection projection_;
  // Empty when the indexed table is not colocated, so has no table tombstone.
  std::string table_tombstone_key_;
  const size_t vector_column_idx_;
  boost::container::small_vector<size_t, 8> covered_column_idxs_;
};

class IndexedTableReader {
 public:
  explicit IndexedTableReader(std::reference_wrapper<const docdb::DocVectorIndex> vector_index)
      : context_(down_cast<const IndexContext&>(vector_index.get().context())),
        row_(context_.projection()) {
  }

  // Can be called again after Close.
  Status Init(HybridTime read_ht, Slice start_key) {
    DCHECK(!iter_);
    // Reading through a projection without the vector column would access rows out of bounds.
    SCHECK_NE(context_.vector_column_idx(), dockv::ReaderProjection::kNotFoundIndex, IllegalState,
              "Vector column is missing in the projection");
    request_scope_ = VERIFY_RESULT(context_.CreateRequestScope());
    iter_ = VERIFY_RESULT(context_.CreateIterator(read_ht, start_key));
    return Status::OK();
  }

  void Close() {
    iter_.reset();
    request_scope_ = RequestScope();
  }

  explicit operator bool() const {
    return iter_ != nullptr;
  }

  Result<bool> FetchNext() {
    for (;;) {
      auto result = VERIFY_RESULT(iter_->PgFetchNext(&row_));
      if (!result) {
        return false;
      }
      auto value = row_.GetValueByIndex(context_.vector_column_idx());
      if (value) {
        return true;
      }
      // Skip entries with NULL vector value.
    }
  }

  Slice current_vector_slice() const {
    return row_.GetValueByIndex(context_.vector_column_idx())->binary_value();
  }

  // Covered column values of the current row, empty when the index has no covered columns. Valid
  // until the next call.
  Result<Slice> current_covered() {
    const auto* covered_columns = context_.covered_columns();
    if (!covered_columns) {
      return Slice();
    }
    auto packer = covered_columns->MakePacker();
    const auto& column_ids = covered_columns->column_ids();
    const auto& column_idxs = context_.covered_column_idxs();
    for (size_t i = 0; i != column_ids.size(); ++i) {
      SCHECK(
          VERIFY_RESULT(packer.AddValue(
              column_ids[i], dockv::PgTableRowPackableValue(row_, column_idxs[i]))),
          IllegalState, Format("Failed to pack covered column $0", column_ids[i]));
    }
    covered_buffer_.Assign(VERIFY_RESULT(docdb::DocVectorIndexCoveredColumns::Complete(packer)));
    return covered_buffer_.AsSlice();
  }

  Slice current_ybctid() const {
    return iter_->GetTupleId();
  }

 private:
  const IndexContext& context_;
  dockv::PgTableRow row_;
  ValueBuffer covered_buffer_;
  // Registered before iter_ takes its snapshot, and released after iter_, by Close and by the
  // member order.
  // Otherwise the participant forgets a transaction applied meanwhile, while the snapshot still has
  // only its intents, so its rows are skipped.
  RequestScope request_scope_;
  docdb::DocRowwiseIteratorPtr iter_;
};

} // namespace

// Blocks vector index backfill after it has inserted its first batch of rows into the index.
bool TEST_block_after_backfilling_first_vector_index_batch = false;

// When set, overrides whether vector index backfill writes reverse mappings. When unset, follows
// the indexed table's owns_vector_reverse_mapping table property.
std::optional<bool> TEST_vector_index_skip_reverse_mapping_backfill = std::nullopt;

// Makes TabletVectorIndexes::ParentDataCompacted() always return false, simulating incomplete
// vector index post-split compaction.
bool TEST_vector_index_force_parent_data_not_compacted = false;

// Makes VectorIndexList::Compact() a no-op for post-split compaction, leaving inherited parent
// data in place. Unlike a pause, the compaction task completes, so re-enabling requires an
// explicit Tablet::TriggerPostSplitCompactionIfNeeded() to compact the indexes.
bool TEST_skip_vector_index_post_split_compaction = false;

class TabletVectorIndexes::PendingDestroys
    : public std::enable_shared_from_this<PendingDestroys> {
 public:
  explicit PendingDestroys(Env& env) : env_(env) {}

  // Queues the index, and schedules Process on the pool unless a task is processing the queue.
  void Add(
      docdb::DocVectorIndexPtr index, rpc::ThreadPool& thread_pool, const std::string& log_prefix)
      EXCLUDES(mutex_);

  // Waits until Process empties the queue.
  void Wait() EXCLUDES(mutex_) {
    UniqueLock lock(mutex_);
    WaitOnConditionVariable(&cond_, &lock, [this]() NO_THREAD_SAFETY_ANALYSIS {
      return !processing_;
    });
  }

  // Waits until no index of this table is queued.
  void WaitDestroyed(const TableId& table_id) EXCLUDES(mutex_) {
    UniqueLock lock(mutex_);
    WaitOnConditionVariable(&cond_, &lock, [this, &table_id]() NO_THREAD_SAFETY_ANALYSIS {
      return std::ranges::none_of(queue_, [&table_id](const auto& entry) {
        return entry.table_id == table_id;
      });
    });
  }

 private:
  class Task;

  struct Entry {
    explicit Entry(docdb::DocVectorIndexPtr vector_index)
        : table_id(vector_index->table_id()), index(std::move(vector_index)) {}

    TableId table_id;
    // Null while Process destroys the index.
    docdb::DocVectorIndexPtr index;
  };

  // Destroys the queued indexes until the queue is empty.
  void Process(const std::string& log_prefix) EXCLUDES(mutex_) {
    for (;;) {
      docdb::DocVectorIndexPtr index;
      {
        std::lock_guard lock(mutex_);
        if (queue_.empty()) {
          processing_ = false;
          break;
        }
        // Leaves the entry, with its table id, queued until the index is destroyed, so that
        // WaitDestroyed sees that the index of the table is being destroyed.
        index = std::move(queue_.front().index);
      }
      auto status = index->Destroy();
      if (status.ok()) {
        // Destroy leaves the removal mark.
        status = docdb::DeleteVectorIndexStorage(env_, index->path());
      }
      // The tserver deletes the storage on startup, see DeleteUnlistedVectorIndexStorages.
      LOG_IF(WARNING, !status.ok())
          << log_prefix << "Failed to destroy vector index " << index->table_id() << ": " << status;
      // Before the pop, since the index refers to the tablet. Outside the lock, since its
      // destructor frees the in-memory chunks.
      index.reset();
      {
        std::lock_guard lock(mutex_);
        queue_.pop_front();
      }
      cond_.notify_all();
    }
    cond_.notify_all();
  }

  Env& env_;
  std::mutex mutex_;
  std::condition_variable cond_;
  std::deque<Entry> queue_ GUARDED_BY(mutex_);
  // Process is scheduled or running.
  bool processing_ GUARDED_BY(mutex_) = false;
};

// The pool also calls Done of a task it refuses or drops on shutdown, without running it. Done runs
// Process then, or Wait would never return.
class TabletVectorIndexes::PendingDestroys::Task : public rpc::ThreadPoolTask {
 public:
  Task(std::shared_ptr<PendingDestroys> pending_destroys, std::string log_prefix)
      : pending_destroys_(std::move(pending_destroys)), log_prefix_(std::move(log_prefix)) {}

 private:
  void Run() override {
    pending_destroys_->Process(log_prefix_);
  }

  void Done(const Status& status) override {
    if (!status.ok()) {
      pending_destroys_->Process(log_prefix_);
    }
    delete this;
  }

  const std::shared_ptr<PendingDestroys> pending_destroys_;
  const std::string log_prefix_;
};

void TabletVectorIndexes::PendingDestroys::Add(
    docdb::DocVectorIndexPtr index, rpc::ThreadPool& thread_pool, const std::string& log_prefix) {
  {
    std::lock_guard lock(mutex_);
    queue_.emplace_back(std::move(index));
    if (std::exchange(processing_, true)) {
      return;
    }
  }
  thread_pool.Enqueue(new Task(shared_from_this(), log_prefix));
}

TabletVectorIndexes::TabletVectorIndexes(
    Tablet* tablet,
    const VectorIndexThreadPoolProvider& thread_pool_provider,
    const VectorIndexCompactionTokenProvider& compaction_token_provider,
    const hnsw::BlockCachePtr& block_cache,
    MetricRegistry* metric_registry)
    : TabletComponent(tablet),
      thread_pool_provider_(thread_pool_provider),
      compaction_token_provider_(compaction_token_provider),
      block_cache_(block_cache),
      mem_tracker_(MemTracker::CreateTracker(-1, "vector_indexes", tablet->mem_tracker())),
      metric_registry_(metric_registry),
      pending_destroys_(std::make_shared<PendingDestroys>(env())) {
}

Status TabletVectorIndexes::Open(const docdb::ConsensusFrontier* frontier)
    NO_THREAD_SAFETY_ANALYSIS {
  // Explicitly set the state of the controller, since table storages can be reopened
  // after being shutdown.
  RETURN_NOT_OK(shutdown_controller_.Start());

  if (frontier && frontier->has_vector_deletion()) {
    SetHasVectorDeletion();
  }
  std::unique_lock lock(vector_indexes_mutex_, std::defer_lock);
  auto tables = metadata().GetAllColocatedTableInfos();
  std::sort(tables.begin(), tables.end(), [](const auto& lhs, const auto& rhs) {
    return lhs->table_id < rhs->table_id;
  });
  for (const auto& table_info : tables) {
    if (!table_info->NeedVectorIndex()) {
      continue;
    }
    VLOG_WITH_PREFIX_AND_FUNC(3) << table_info->ToString();
    if (!lock.owns_lock()) {
      lock.lock();
    }
    auto it = binary_search_iterator(
        tables.begin(), tables.end(), table_info->index_info->indexed_table_id(), std::less<void>(),
        [](const auto& table_info) { return table_info->table_id; });
    SCHECK(it != tables.end(), IllegalState,
           "Indexed table not found: $0", table_info->index_info->indexed_table_id());
    RETURN_NOT_OK(DoCreateIndex(*table_info, *it, /* bootstrap = */ true));
  }

  // A backfill aborted by the operation pause of the storage replacement this Open() completes
  // asked for a retry that could have fired while the indexes were gone. Re-arm it, now that they
  // are back, or drop the request when no index is left to backfill, e.g. after the index was
  // dropped or restored away.
  if (backfill_retry_pending_.load(std::memory_order_acquire)) {
    if (has_vector_indexes_.load(std::memory_order_acquire)) {
      ScheduleBackfillRetry(FLAGS_vector_index_backfill_retry_delay_ms * 1ms);
    } else {
      backfill_retry_pending_.store(false, std::memory_order_release);
    }
  }
  return Status::OK();
}

Status TabletVectorIndexes::CreateIndex(
    const TableInfo& index_table, const TableInfoPtr& indexed_table, bool bootstrap) {
  VLOG_WITH_FUNC(2)
      << "index_table: " << index_table.ToString() << " indexed_table: "
      << indexed_table->ToString() << " bootstrap: " << bootstrap;
  std::lock_guard lock(vector_indexes_mutex_);
  return DoCreateIndex(index_table, indexed_table, bootstrap);
}

Status TabletVectorIndexes::CreateIndexIfMissing(
    const TableInfo& index_table, const TableInfoPtr& indexed_table, bool bootstrap) {
  std::lock_guard lock(vector_indexes_mutex_);
  if (vector_indexes_map_.contains(index_table.table_id)) {
    LOG_WITH_PREFIX(INFO) << "Vector index " << index_table.table_id << " already exists";
    return Status::OK();
  }
  return DoCreateIndex(index_table, indexed_table, bootstrap);
}

Status TabletVectorIndexes::CreateSkippedIndexes(
    const TableInfoPtr& indexed_table, bool bootstrap) {
  std::lock_guard lock(vector_indexes_mutex_);
  for (const auto& table_info : metadata().GetAllColocatedTableInfos()) {
    if (!table_info->NeedVectorIndex() ||
        table_info->index_info->indexed_table_id() != indexed_table->table_id ||
        vector_indexes_map_.count(table_info->table_id)) {
      continue;
    }
    RETURN_NOT_OK(DoCreateIndex(*table_info, indexed_table, bootstrap));
  }
  return Status::OK();
}

Status TabletVectorIndexes::PrepareAddIndex(
    const TableId& table_id, const qlexpr::IndexInfo& index_info) {
  TEST_SYNC_POINT("TabletVectorIndexes::PrepareAddIndex");
  pending_destroys_->WaitDestroyed(table_id);
  auto storage_dir = metadata().vector_index_dir(index_info.vector_idx_options());
  if (!docdb::IsVectorIndexStorageMarkedRemoved(env(), storage_dir)) {
    return Status::OK();
  }
  LOG_WITH_PREFIX(INFO)
      << "Deleting the storage the removal of vector index " << table_id << " left at "
      << storage_dir;
  // Fails the apply on an error, since the index must not use this storage. The replay after the
  // restart retries.
  return docdb::DeleteVectorIndexStorage(env(), storage_dir);
}

// TODO(vector_index): Can insert in front of existing indexes and so shift their positions, which
// docdb::StorageSet uses to address them. See the TODO there.
void InsertVectorIndex(docdb::DocVectorIndexes& indexes, const docdb::DocVectorIndexPtr& index) {
  auto it = std::upper_bound(
      indexes.begin(), indexes.end(), index, [](const auto& lhs, const auto& rhs) {
    return lhs->column_id() < rhs->column_id();
  });
  indexes.insert(it, index);
}

Status TabletVectorIndexes::DoCreateIndex(
    const TableInfo& index_table, const TableInfoPtr& indexed_table, bool bootstrap) {
  SCHECK(shutdown_controller_.IsRunning(), ShutdownInProgress, "Tablet vector indexes shutdown");

  // The indexed column could be missing from the schema: e.g. a PITR restore resurrects a
  // PREPARING index table and re-sends AddTableToTablet before restoring the pre-drop schema
  // (#33276). Rows cannot be read through such a projection, so don't instantiate the index;
  // CreateSkippedIndexes instantiates it once an alter brings the column back.
  const auto& vector_idx_options = index_table.index_info->vector_idx_options();
  const ColumnId vector_column_id(vector_idx_options.column_id());
  if (indexed_table->schema().find_column_by_id(vector_column_id) == Schema::kColumnNotFound) {
    LOG_WITH_PREFIX(WARNING)
        << "Skip creating vector index " << index_table.table_id << ": column " << vector_column_id
        << " is missing in the indexed table schema: " << indexed_table->ToString();
    return Status::OK();
  }
  for (auto id : vector_idx_options.covered_column_ids()) {
    if (indexed_table->schema().find_column_by_id(ColumnId(id)) == Schema::kColumnNotFound) {
      LOG_WITH_PREFIX(WARNING)
          << "Skip creating vector index " << index_table.table_id << ": covered column " << id
          << " is missing in the indexed table schema: " << indexed_table->ToString();
      return Status::OK();
    }
  }

  has_vector_indexes_ = true;
  if (vector_indexes_map_.count(index_table.table_id)) {
    // The master re-sends AddTableToTablet for a PREPARING table on every sys catalog reload
    // (master failover, PITR restore), so the index can already be here.
    VLOG_WITH_PREFIX(1) << "Vector index for " << index_table.table_id << " already exists";
    return Status::OK();
  }
  RSTATUS_DCHECK_EQ(index_table.table_id, index_table.index_info->table_id(), InvalidArgument,
                    "Wrong table id in index");

  auto vector_index_thread_pool_provider = [this]() {
    return docdb::DocVectorIndexThreadPools {
        .thread_pool = thread_pool_provider_(VectorIndexThreadPoolType::kBackground),
        .insert_thread_pool = thread_pool_provider_(VectorIndexThreadPoolType::kInsert),
        .compaction_token = compaction_token_provider_(),
    };
  };

  auto covered_columns = VERIFY_RESULT(docdb::DocVectorIndexCoveredColumns::Make(
      indexed_table->schema(), vector_idx_options));
  auto index_context = std::make_unique<IndexContext>(
      tablet(), *indexed_table, vector_column_id, covered_columns);

  MetricEntityPtr vector_index_metric_entity;
  if (metric_registry_) {
    vector_index_metric_entity = index_table.CreateMetricEntity(metric_registry_);
  }

  auto vector_index = VERIFY_RESULT(docdb::CreateDocVectorIndex(
      AddSuffixToLogPrefix(LogPrefix(), Format(" VI $0", index_table.table_id)),
      metadata().vector_index_dir(index_table.index_info->vector_idx_options()),
      vector_index_thread_pool_provider, indexed_table->doc_read_context->table_key_prefix(),
      docdb::TableWritesReverseMapping(
          indexed_table->schema().table_properties().writes_vector_reverse_mapping()),
      index_table.hybrid_time, metadata().split_generation(),
      *index_table.index_info, std::move(covered_columns), std::move(index_context),
      // A shut down index of a replaced storage (e.g. truncate) could still be referenced, e.g. by
      // an aborted backfill, so its tracker could still exist.
      block_cache_, MemTracker::FindOrCreateTracker(-1, index_table.table_id, mem_tracker_),
      vector_index_metric_entity));
  vector_index->SetDeactivatedHybridTime(index_table.vector_index_deactivated_ht);

  // Backfilling before the indexed table's reverse mapping repair would put vectors without a
  // reverse mapping entry into the index, which compaction then drops; the repair launches it. Read
  // the mark here, under vector_indexes_mutex_: the repair clears it before listing the indexes to
  // launch, so either this sees it cleared or the repair sees this index.
  bool repair_pending = indexed_table->vector_reverse_mapping_repair_pending;
  if (auto current = metadata().GetTableInfo(indexed_table->table_id); current.ok()) {
    repair_pending = (**current).vector_reverse_mapping_repair_pending;
  }
  if (repair_pending && !bootstrap) {
    // A failed repair is not repeated until the tablet restarts, so the backfill would wait
    // forever, and with it a CREATE INDEX waiting for the backfill.
    if (auto failure = RepairFailure(indexed_table->table_id); !failure.ok()) {
      vector_index->SetBackfillStatus(failure);
    } else {
      LOG_WITH_PREFIX(INFO)
          << "Waiting for the reverse mapping repair of " << indexed_table->table_id
          << " to backfill " << index_table.table_id;
    }
  }

  // A restore that reactivates the index relaunches its backfill, see ScheduleBackfillAfterRestore.
  if (!bootstrap && !index_table.vector_index_deactivated_ht.is_valid() && !repair_pending) {
    // Using non-blocking operation to avoid deadlock during shutdown. This is safe because
    // ScheduleBackfill handles errors from the backfill task gracefully.
    auto read_op = tablet().CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
    if (read_op.ok()) {
      ScheduleBackfill(
          vector_index, indexed_table, Slice(), index_table.hybrid_time, index_table.op_id,
          std::make_shared<ScopedRWOperation>(std::move(read_op)));
    } else {
      LOG_WITH_PREFIX_AND_FUNC(WARNING)
          << "Failed to create operation for backfill: " << read_op.CreateStatus();
    }
  }

  // Enable vector index compaction only when new vector index has been added to all collections.
  {
    auto it = vector_indexes_map_.emplace(index_table.table_id, std::move(vector_index)).first;
    auto scope_exit = !bootstrap
        ? MakeOptionalScopeExit([&it] { it->second->EnableAutoCompactions(); }) : std::nullopt;

    auto& indexes = vector_indexes_list_;
    if (!indexes) {
      indexes = std::make_shared<std::vector<docdb::DocVectorIndexPtr>>(1, it->second);
      return Status::OK();
    }
    TEST_SYNC_POINT("TabletVectorIndexes::DoCreateIndex:BeforeListUpdate");
    auto new_indexes = std::make_shared<docdb::DocVectorIndexes>();
    new_indexes->reserve(indexes->size() + 1);
    *new_indexes = *indexes;
    InsertVectorIndex(*new_indexes, it->second);
    indexes = std::move(new_indexes);
  }

  return Status::OK();
}

namespace {

class VectorIndexBackfillContext;

class ReverseMappingBackfiller : public rocksdb::DirectWriter {
 public:
  explicit ReverseMappingBackfiller(OpId op_id) : op_id_(op_id) {
  }

  void Apply(Tablet& tablet, const VectorIndexBackfillContext& context);

 private:
  Status Apply(rocksdb::DirectWriteHandler& handler) override;

  const VectorIndexBackfillContext* context_ = nullptr;
  const OpId op_id_;
};
using ReverseMappingBackfillerPtr = std::unique_ptr<ReverseMappingBackfiller>;

YB_STRONGLY_TYPED_BOOL(WriteReverseMapping);

class VectorIndexBackfillContext {
 public:
  struct ReverseMappingEntry {
    Slice ybctid;
    // See dockv::EncodedDocVectorValue::id.
    Slice vector_id;
  };

  VectorIndexBackfillContext(
      HybridTime backfill_ht, docdb::DocVectorIndex& index,
      WriteReverseMapping write_reverse_mapping)
      : backfill_ht_(backfill_ht), index_(index), write_reverse_mapping_(write_reverse_mapping),
        batch_(index.CreateInsertBatch()) {
  }

  // covered is empty when the index has no covered columns.
  Status Add(Slice ybctid, Slice value, Slice covered) {
    ++num_rows_;
    payload_bytes_ += ybctid.size() + covered.size();
    if (write_reverse_mapping_) {
      reverse_mapping_entries_.push_back(ReverseMappingEntry {
        .ybctid = arena_.DupSlice(ybctid),
        .vector_id = arena_.DupSlice(dockv::EncodedDocVectorValue::FromSlice(value).id),
      });
    }
    // The row is written at or below the backfill time, so the vector is visible from it.
    return batch_->Add(value, ybctid, backfill_time(), covered);
  }

  // Inserts the rows added since the last insert into the index.
  Result<size_t> Insert(const docdb::InsertOptions& options) {
    auto batch = std::exchange(batch_, index_.CreateInsertBatch());
    return index_.Insert(std::move(*batch), options);
  }

  void Reset() {
    num_rows_ = 0;
    payload_bytes_ = 0;
    reverse_mapping_entries_.clear();
    arena_.Reset(ResetMode::kKeepLast);
  }

  DocHybridTime backfill_time() const {
    return DocHybridTime(backfill_ht_, kMinWriteId);
  }

  docdb::DocVectorIndex& index() const {
    return index_;
  }

  size_t num_rows() const {
    return num_rows_;
  }

  // Bytes of the ybctids and covered values of the rows added since the last reset.
  size_t payload_bytes() const {
    return payload_bytes_;
  }

  const std::vector<ReverseMappingEntry>& reverse_mapping_entries() const {
    return reverse_mapping_entries_;
  }

 private:
  const HybridTime backfill_ht_;
  docdb::DocVectorIndex& index_;
  const WriteReverseMapping write_reverse_mapping_;
  docdb::DocVectorIndexInsertBatchPtr batch_;
  size_t num_rows_ = 0;
  size_t payload_bytes_ = 0;
  std::vector<ReverseMappingEntry> reverse_mapping_entries_;
  Arena arena_;
};

class VectorIndexBackfillHelper : public VectorIndexBackfillContext {
 public:
  VectorIndexBackfillHelper(
      HybridTime backfill_ht, OpId op_id, docdb::DocVectorIndex& index,
      ReverseMappingBackfillerPtr reverse_mapping_backfiller)
      : VectorIndexBackfillContext(
            backfill_ht, index, WriteReverseMapping(reverse_mapping_backfiller != nullptr)),
        op_id_(op_id),
        reverse_mapping_backfiller_(std::move(reverse_mapping_backfiller)) {
  }

  void SetChunkSize(size_t chunk_size) {
    chunk_size_ = chunk_size;
  }

  // Rows collected before they are inserted into the vector index. 0 means no limit.
  void SetMaxBatchSize(size_t max_batch_size) {
    max_batch_size_ = max_batch_size;
  }

  // Vectors a chunk takes. 0 means unknown.
  void SetChunkCapacity(size_t chunk_capacity) {
    chunk_capacity_ = chunk_capacity;
  }

  size_t num_batches() const {
    return num_batches_;
  }

  size_t num_entries() const {
    return num_entries_;
  }

  // The chunk memory estimate counts only vectors, so large payloads are limited separately.
  bool NeedFlush() {
    if (max_batch_size_ && num_rows() >= max_batch_size_) {
      return true;
    }
    // A batch that does not fit the room left in the chunk rolls the chunk, leaving that room
    // unused. So a batch cut short by its payloads is followed by one that fills the chunk.
    // The room left is an estimate: live writes and flushes during backfill change the chunk too.
    if (chunk_capacity_ && vectors_in_chunk_ + num_rows() >= chunk_capacity_) {
      return true;
    }
    auto max_payload_bytes = FLAGS_vector_index_backfill_max_batch_payload_bytes;
    return max_payload_bytes && payload_bytes() >= max_payload_bytes;
  }

  Status Flush(Tablet& tablet, Slice next_ybctid) {
    ++num_batches_;

    if (reverse_mapping_backfiller_) {
      reverse_mapping_backfiller_->Apply(tablet, *this);
    }

    docdb::ConsensusFrontiers frontiers;
    if (next_ybctid.empty()) {
      frontiers.Largest().SetBackfillDone();
    } else {
      frontiers.Largest().SetBackfillPosition(next_ybctid);
    }
    // The backfill covers every write up to the op that created the index and later ones reach it
    // live, so that OpId is the flushed OpId of a backfill chunk; it bounds bootstrap replay.
    // Largest only: the entries come from the regular DB, so the chunk pins no WAL entry, see
    // Tablet::EarliestNeededLogIndexForVectorIndexes.
    frontiers.Largest().set_op_id(op_id_);
    docdb::InsertOptions options {
      .frontiers = &frontiers,
      .chunk_size = chunk_size_,
      .reservation_mode = rocksdb::Cache::ReservationMode::kAlways,
    };
    auto num_entries = num_rows();
    TEST_SYNC_POINT_CALLBACK("VectorIndexBackfillHelper::Flush:NumEntries", &num_entries);
    auto num_inserted = VERIFY_RESULT_PREPEND(Insert(options), "Insert entries");
    index().metrics().backfill_inserted_entries->IncrementBy(num_inserted);
    num_entries_ += num_entries;
    vectors_in_chunk_ += num_inserted;
    if (chunk_capacity_ && vectors_in_chunk_ >= chunk_capacity_) {
      vectors_in_chunk_ = 0;
    }

    if (!next_ybctid.empty()) {
      Reset();
    }

    return Status::OK();
  }

 private:
  const OpId op_id_;
  size_t chunk_size_ = 0;
  size_t max_batch_size_ = 0;
  size_t chunk_capacity_ = 0;
  size_t vectors_in_chunk_ = 0;
  size_t num_batches_ = 0;
  size_t num_entries_ = 0;
  ReverseMappingBackfillerPtr reverse_mapping_backfiller_ = nullptr;
};

void ReverseMappingBackfiller::Apply(Tablet& tablet, const VectorIndexBackfillContext& context) {
  if (!context_) {
    context_ = &context;
  }
  DCHECK_EQ(context_, &context); // Sanity check.

  docdb::ConsensusFrontiers frontiers;
  frontiers.Smallest().set_op_id(op_id_);
  frontiers.Largest().set_op_id(op_id_);
  rocksdb::WriteBatch write_batch;
  write_batch.SetDirectWriter(this);
  tablet.WriteToRocksDB(frontiers, &write_batch, docdb::StorageDbType::kRegular);
}

// Required by rocksdb::WriteBatch in Apply().
Status ReverseMappingBackfiller::Apply(rocksdb::DirectWriteHandler& handler) {
  DCHECK_ONLY_NOTNULL(context_);

  const auto backfill_time = context_->backfill_time();

  // Backfiller always uses legacy format, while table-owned vector reverse mapping uses v1 format.
  for (const auto& entry : context_->reverse_mapping_entries()) {
    docdb::DocVectorIndex::ApplyReverseEntry(
        handler, entry.ybctid, entry.vector_id, backfill_time);
  }
  return Status::OK();
}

} // namespace

Status TabletVectorIndexes::Backfill(
    const docdb::DocVectorIndexPtr& vector_index, const TableInfo& indexed_table, Slice from_key,
    HybridTime backfill_ht, OpId op_id) {
  LOG_WITH_PREFIX_AND_FUNC(INFO)
      << "vector_index: " << AsString(*vector_index) << ", indexed_table: "
      << indexed_table.ToString() << ", from_key: " << from_key.ToDebugHexString()
      << ", backfill_ht: " << backfill_ht;

  if (FLAGS_TEST_sleep_before_vector_index_backfill_seconds) {
    std::this_thread::sleep_for(FLAGS_TEST_sleep_before_vector_index_backfill_seconds * 1s);
  }

  if (FLAGS_TEST_fail_vector_index_backfill) {
    return STATUS(IOError, kInjectedBackfillFailure);
  }

  // The backfill task holds only a non-blocking ScopedRWOperation here (not the tablet metadata
  // apply lock), so a test may park it until the tablet starts shutting down without wedging the
  // tserver. On release, the backfill fails fast if the tablet is shutting down.
  TEST_SYNC_POINT("TabletVectorIndexes::Backfill:Start");

  // Held for the whole backfill, so StartShutdownStorages, which pauses blocking operations before
  // it stops the vector index, does not stop it while a batch is inserted.
  // The pause also disables new blocking operations, so the next batch fails with TryAgain, which
  // ScheduleBackfill retries: waiting here would block the drain of this task's non-blocking
  // operation.
  auto blocking_op = tablet().CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(blocking_op);

  // AllowedHistoryCutoff retains the history at backfill_ht until the backfill is done.
  // Fail with SnapshotTooOld if it is gone anyway: reading at backfill_ht then could build an
  // incorrect index, and a retry reads at the same backfill_ht.
  if (PREDICT_TRUE(FLAGS_backfill_index_check_snapshot_too_old)) {
    auto backfill_read_op = ScopedReadOperation::Create(
        &tablet(), RequireLease::kFalse, ReadHybridTime::SingleTime(backfill_ht));
    if (!backfill_read_op.ok()) {
      if (backfill_read_op.status().IsSnapshotTooOld() && tablet().metrics()) {
        tablet().metrics()->Increment(TabletCounters::kBackfillReadsRejectedBelowHistoryCutoff);
      }
      return backfill_read_op.status();
    }
  }

  // Closed after each batch, so its request scope holds back transaction cleanup for one batch.
  IndexedTableReader reader(*vector_index);

  // The per-index decision keeps the reverse mapping backfill and the payload mode of the chunks
  // consistent with each other.
  const bool store_payload = vector_index->StoresPayload();
  ReverseMappingBackfillerPtr reverse_mapping_backfiller;
  const bool skip_reverse_mapping_backfill =
      TEST_vector_index_skip_reverse_mapping_backfill.value_or(
          store_payload ||
          indexed_table.schema().table_properties().owns_vector_reverse_mapping());
  if (!skip_reverse_mapping_backfill) {
    reverse_mapping_backfiller = std::make_unique<ReverseMappingBackfiller>(op_id);
  }

  // Expecting one row at most.
  VectorIndexBackfillHelper helper(
      backfill_ht, op_id, *vector_index, std::move(reverse_mapping_backfiller));

  // Convert the byte budget into a vector count using the index implementation's own per-vector
  // memory layout. The same number of vectors with different numbers of dimensions can consume
  // very different amounts of memory, so the wrapper (usearch/hnswlib) computes the equivalent
  // vector count from its internal per-node accounting.
  const size_t bytes_limit = FLAGS_vector_index_backfill_single_chunk_size_bytes;
  const size_t limit = bytes_limit ? vector_index->EstimateNumVectorsForBytes(bytes_limit) : 0;
  size_t chunk_size = 0;
  if (limit != 0) {
    RETURN_NOT_OK(reader.Init(backfill_ht, from_key));
    while (VERIFY_RESULT(reader.FetchNext()) && chunk_size < limit) {
      ++chunk_size;
    }
    reader.Close();
  }
  TEST_SYNC_POINT_CALLBACK("TabletVectorIndexes::Backfill:ChunkSize", &chunk_size);
  helper.SetChunkSize(chunk_size);

  // Insert rows in batches of the default chunk capacity, but no larger than the backfill chunk
  // size. Either one that is 0 does not apply. Payloads also limit a batch, see NeedFlush.
  const size_t default_chunk_capacity = vector_index->DefaultChunkCapacity();
  const size_t max_batch_size = default_chunk_capacity && chunk_size
      ? std::min(default_chunk_capacity, chunk_size) : std::max(default_chunk_capacity, chunk_size);
  helper.SetMaxBatchSize(max_batch_size);
  // See VectorLSM::CreateNewMutableChunk.
  helper.SetChunkCapacity(chunk_size ? chunk_size : default_chunk_capacity);
  LOG_WITH_FUNC(INFO)
      << "Backfill with chunk size " << chunk_size << " (batch size: " << max_batch_size
      << ", memory budget: " << bytes_limit << " bytes, vector limit: " << limit << ")";

  auto next_key = from_key.ToBuffer();
  for (;;) {
    if (tablet().IsShutdownRequested()) {
      LOG_WITH_FUNC(INFO) << "Exit: " << AsString(*vector_index);
      return Status::OK();
    }
    if (!shutdown_controller_.IsRunning()) {
      // Reachable only on tablet shutdown, which the check above already covers: the controller is
      // stopped by StartShutdownStorages after the blocking operation pause, and that pause waits
      // for blocking_op, which this backfill holds for its whole loop. So a truncate or a
      // restore cannot stop it from under a running backfill, and no retry has to be asked for.
      LOG_WITH_FUNC(INFO) << "Vector index shutdown: " << AsString(*vector_index);
      return Status::OK();
    }
    if (helper.num_batches() && TEST_block_after_backfilling_first_vector_index_batch) {
      std::this_thread::sleep_for(10ms);
      continue;
    }
    if (!reader) {
      RETURN_NOT_OK(reader.Init(backfill_ht, next_key));
      TEST_SYNC_POINT("TabletVectorIndexes::Backfill:ReaderOpened");
    }
    if (!VERIFY_RESULT(reader.FetchNext())) {
      break;
    }
    auto ybctid = reader.current_ybctid();
    if (helper.NeedFlush()) {
      RETURN_NOT_OK(helper.Flush(tablet(), ybctid));
      // The next batch reads this row again, through a new iterator.
      next_key = ybctid.ToBuffer();
      reader.Close();
      if (FLAGS_TEST_sleep_after_vector_index_backfill_chunk_ms) {
        std::this_thread::sleep_for(FLAGS_TEST_sleep_after_vector_index_backfill_chunk_ms * 1ms);
      }
      continue;
    }
    RETURN_NOT_OK(helper.Add(
        ybctid, reader.current_vector_slice(), VERIFY_RESULT(reader.current_covered())));
  }

  RETURN_NOT_OK(helper.Flush(tablet(), Slice()));
  reader.Close();

  LOG_WITH_PREFIX_AND_FUNC(INFO)
      << "Backfilled " << AsString(*vector_index) << ": " << helper.num_entries() << " entries in "
      << helper.num_batches() << " batches";

  // blocking_op covers both flushes below: Tablet::Flush releases its own one before the vector
  // index flush, so it is passed kNoScopedOperation.
  // TODO(vector_index) Need to handle scenario when regular db was not flushed before restart.
  RETURN_NOT_OK_PREPEND(
      Flush(FlushMode::kSync, FlushFlags::kRegular | FlushFlags::kNoScopedOperation,
            rocksdb::FlushReason::kVectorIndexBackfill),
      "Flush regular DB");
  RETURN_NOT_OK_PREPEND(vector_index->Flush(), "Flush vector index");
  return Status::OK();
}

void TabletVectorIndexes::LaunchBackfillsIfNecessary() {
  backfills_launched_.store(true);
  for (const auto& table_info : metadata().GetAllColocatedTableInfos()) {
    if (table_info->vector_reverse_mapping_repair_pending) {
      ScheduleReverseMappingRepair(table_info->table_id);
    }
  }
  auto list = List();
  LOG_WITH_PREFIX_AND_FUNC(INFO) << "list: " << AsString(list);
  if (!list) {
    // The storages are being replaced: the indexes are torn down and not re-created yet. Leave the
    // retry request pending for Open() to re-arm once they are back.
    return;
  }
  // Cleared only here, where the indexes have actually been observed, and before the TryAgain path
  // below can set it again.
  backfill_retry_pending_.store(false, std::memory_order_release);
  std::shared_ptr<ScopedRWOperation> read_op;
  for (const auto& vector_index : *list) {
    if (vector_index->IsDeactivated()) {
      continue;
    }
    auto done = vector_index->BackfillDone();
    if (done.ok() && *done) {
      continue;
    }
    std::string backfill_key;
    auto flushed_frontier = vector_index->GetFlushedFrontier();
    if (flushed_frontier) {
      if (flushed_frontier->backfill_done()) {
        continue;
      }
      backfill_key = flushed_frontier->backfill_key();
    }
    if (backfill_key.empty()) {
      LOG_WITH_PREFIX_AND_FUNC(INFO)
          << "Start " << AsString(*vector_index);
    } else {
      LOG_WITH_PREFIX_AND_FUNC(INFO)
          << "Continue " << AsString(*vector_index) << " from "
          << Slice(backfill_key).ToDebugHexString();
    }

    auto table_info_res = metadata().GetTableInfo(vector_index->table_id());
    if (!table_info_res.ok()) {
        LOG_WITH_PREFIX_AND_FUNC(DFATAL)
            << "Failed to obtain table info for " << AsString(*vector_index) << ": "
            << table_info_res.status();
        continue;
    }

    const auto& indexed_table_id = (**table_info_res).index_info->indexed_table_id();
    auto indexed_table_info_res = metadata().GetTableInfo(indexed_table_id);
    if (!indexed_table_info_res.ok()) {
        LOG_WITH_PREFIX_AND_FUNC(DFATAL)
            << "Failed to obtain indexed table info for " << AsString(*vector_index) << "/"
            << indexed_table_id << ": " << indexed_table_info_res.status();
        continue;
    }
    if ((**indexed_table_info_res).vector_reverse_mapping_repair_pending) {
      // Launched again by the repair once it is done, unless it failed.
      if (auto failure = RepairFailure(indexed_table_id); !failure.ok()) {
        vector_index->SetBackfillStatus(failure);
      } else {
        LOG_WITH_PREFIX_AND_FUNC(INFO)
            << "Waiting for the reverse mapping repair of " << indexed_table_id
            << " to backfill " << AsString(*vector_index);
      }
      continue;
    }

    if (!read_op) {
      // Using non-blocking operation to avoid deadlock during shutdown. This is safe because
      // ScheduleBackfill handles errors from the backfill task gracefully.
      read_op = std::make_shared<ScopedRWOperation>(
          tablet().CreateScopedRWOperationNotBlockingRocksDbShutdownStart());
    }
    if (!read_op->ok()) {
      auto status = read_op->CreateStatus();
      LOG_WITH_PREFIX_AND_FUNC(WARNING) << "Failed to create operation for backfill: " << status;
      if (status.IsTryAgain()) {
        // The storages are still being replaced, so no backfill task will run to ask for a retry.
        ScheduleBackfillRetry(FLAGS_vector_index_backfill_retry_delay_ms * 1ms);
      }
      return;
    }

    ScheduleBackfill(
        vector_index, *indexed_table_info_res, backfill_key, (**table_info_res).hybrid_time,
        (**table_info_res).op_id, read_op);
  }
}

void TabletVectorIndexes::ScheduleReverseMappingRepair(const TableId& table_id) {
  // Taken before queuing, like a backfill's, so the tablet cannot shut down under the queued task.
  // Non-blocking to avoid a deadlock during shutdown.
  auto read_op = std::make_shared<ScopedRWOperation>(
      tablet().CreateScopedRWOperationNotBlockingRocksDbShutdownStart());
  if (!read_op->ok()) {
    auto status = read_op->CreateStatus();
    LOG_WITH_PREFIX_AND_FUNC(WARNING)
        << "Failed to create operation for the reverse mapping repair of " << table_id << ": "
        << status;
    if (status.IsTryAgain()) {
      // The storages are being replaced, the retry relaunches the repair once they are back.
      ScheduleBackfillRetry(FLAGS_vector_index_backfill_retry_delay_ms * 1ms);
    }
    return;
  }
  {
    std::lock_guard lock(tasks_mutex_);
    if (failed_repairs_.contains(table_id) || !repairs_in_flight_.insert(table_id).second) {
      return;
    }
  }
  thread_pool_provider_(VectorIndexThreadPoolType::kBackfill)->EnqueueFunctor(
      [this, table_id, read_op = std::move(read_op)] {
    auto status = RepairReverseMapping(table_id);
    {
      std::lock_guard lock(tasks_mutex_);
      repairs_in_flight_.erase(table_id);
      if (!status.ok() && !status.IsTryAgain() && !status.IsShutdownInProgress()) {
        // Not repeated until the tablet restarts: the scan would most likely fail the same way.
        failed_repairs_.emplace(table_id, status);
      }
    }
    if (status.ok()) {
      if (!IndexesOf(table_id).empty()) {
        // Launches the backfills of the table's vector indexes, held back until now.
        ScheduleBackfillRetry(0ms);
      }
    } else if (status.IsTryAgain()) {
      // A storage replacement, which aborts the backfills too; the retry relaunches both.
      LOG_WITH_PREFIX(WARNING)
          << "Reverse mapping repair of " << table_id << " aborted: " << status;
      ScheduleBackfillRetry(FLAGS_vector_index_backfill_retry_delay_ms * 1ms);
    } else if (!status.IsShutdownInProgress()) {
      // The table's vector indexes stay held back, so fail the backfills someone may wait for.
      // Injected by tests, don't crash the debug build for it.
      if (status.message() == Slice(kInjectedRepairFailure)) {
        LOG_WITH_PREFIX(WARNING)
            << "Reverse mapping repair of " << table_id << " failed: " << status;
      } else {
        LOG_WITH_PREFIX(DFATAL)
            << "Reverse mapping repair of " << table_id << " failed: " << status;
      }
      for (const auto& vector_index : IndexesOf(table_id)) {
        vector_index->SetBackfillStatus(status);
      }
    }
  });
}

Status TabletVectorIndexes::RepairFailure(const TableId& indexed_table_id) {
  std::lock_guard lock(tasks_mutex_);
  auto it = failed_repairs_.find(indexed_table_id);
  return it == failed_repairs_.end() ? Status::OK() : it->second;
}

std::vector<docdb::DocVectorIndexPtr> TabletVectorIndexes::IndexesOf(
    const TableId& indexed_table_id) {
  std::vector<docdb::DocVectorIndexPtr> result;
  auto list = List();
  if (!list) {
    return result;
  }
  for (const auto& vector_index : *list) {
    auto table_info = metadata().GetTableInfo(vector_index->table_id());
    if (table_info.ok() && (**table_info).index_info &&
        (**table_info).index_info->indexed_table_id() == indexed_table_id) {
      result.push_back(vector_index);
    }
  }
  return result;
}

// The repair is not resumable: a restart before it is done starts over, rewriting the same entries.
// So the pending mark is cleared only once the regular DB holding the entries is flushed.
Status TabletVectorIndexes::RepairReverseMapping(const TableId& table_id) {
  while (FLAGS_TEST_pause_vector_reverse_mapping_repair && !tablet().IsShutdownRequested()) {
    std::this_thread::sleep_for(10ms);
  }
  if (tablet().IsShutdownRequested()) {
    return STATUS(ShutdownInProgress, "Tablet is shutting down");
  }
  if (FLAGS_TEST_fail_vector_reverse_mapping_repair) {
    return STATUS(IOError, kInjectedRepairFailure);
  }
  auto table_info = metadata().GetTableInfo(table_id);
  if (!table_info.ok() || !(**table_info).vector_reverse_mapping_repair_pending) {
    // Dropped, or already repaired.
    return Status::OK();
  }
  RETURN_NOT_OK(tablet().WriteMissingVectorReverseMappings(**table_info, (**table_info).op_id));

  auto flush_op = tablet().CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(flush_op);
  RETURN_NOT_OK_PREPEND(
      Flush(FlushMode::kSync, FlushFlags::kRegular | FlushFlags::kNoScopedOperation,
            rocksdb::FlushReason::kVectorReverseMappingRepair),
      "Flush regular DB");
  auto status = metadata().SetVectorReverseMappingRepairPending(table_id, false);
  if (status.IsNotFound()) {
    // Dropped during the repair.
    return Status::OK();
  }
  RETURN_NOT_OK(status);
  status = metadata().Flush();
  if (!status.ok()) {
    // The entries are durable and the mark is cleared in memory; a later superblock flush persists
    // that. Retried as TryAgain, which launches the backfills held back for this table.
    return STATUS_FORMAT(TryAgain, "Failed to flush the cleared repair mark: $0", status);
  }
  LOG_WITH_PREFIX(INFO) << "Reverse mapping repair of " << table_id << " done";
  return Status::OK();
}

void TabletVectorIndexes::ScheduleBackfill(
    const docdb::DocVectorIndexPtr& vector_index, const TableInfoPtr& indexed_table, Slice key,
    HybridTime backfill_ht, OpId op_id, std::shared_ptr<ScopedRWOperation> read_op) {
  // LaunchBackfillsIfNecessary relaunches every index that is not done, also outside of the storage
  // replacements that abort the running backfills, e.g. after a reverse mapping repair.
  {
    std::lock_guard lock(tasks_mutex_);
    if (!backfills_in_flight_.insert(vector_index->table_id()).second) {
      VLOG_WITH_PREFIX_AND_FUNC(1) << "Already running: " << AsString(*vector_index);
      return;
    }
  }
  // New attempt, forget the error from the last one.
  vector_index->SetBackfillStatus(Status::OK());
  thread_pool_provider_(VectorIndexThreadPoolType::kBackfill)->EnqueueFunctor(
      [this, vector_index, backfill_ht, key = key.ToBuffer(), op_id, indexed_table,
       read_op = std::move(read_op)] {
    auto status = Backfill(vector_index, *indexed_table, key, backfill_ht, op_id);
    {
      std::lock_guard lock(tasks_mutex_);
      backfills_in_flight_.erase(vector_index->table_id());
    }
    if (status.IsShutdownInProgress() || status.IsTryAgain()) {
      LOG_WITH_PREFIX(WARNING) << "Backfill " << AsString(vector_index) << " aborted: " << status;
      if (status.IsTryAgain()) {
        // An operation pause taken to replace the tablet storages, e.g. by a truncate or a restore.
        // The replacement re-creates the vector indexes, so retry through
        // LaunchBackfillsIfNecessary rather than resuming this task: this index object is gone by
        // then.
        ScheduleBackfillRetry(FLAGS_vector_index_backfill_retry_delay_ms * 1ms);
      }
    } else if (!status.ok()) {
      // Unlike TryAgain, this doesn't schedule a retry, so record it for whoever waits on the
      // backfill.
      vector_index->SetBackfillStatus(status);
      // Injected by tests, don't crash the debug build for it.
      if (status.message() == Slice(kInjectedBackfillFailure)) {
        LOG_WITH_PREFIX(WARNING) << "Backfill " << AsString(vector_index) << " failed: " << status;
      } else {
        LOG_WITH_PREFIX(DFATAL) << "Backfill " << AsString(vector_index) << " failed: " << status;
      }
    }
  });
}

void TabletVectorIndexes::SetScheduler(rpc::Scheduler* scheduler) {
  scheduler_ = scheduler;
  backfill_retry_task_.Bind(scheduler);
}

void TabletVectorIndexes::ScheduleBackfillAfterRestore() {
  // Before Tablet::Start, e.g. a restore replayed by bootstrap, Start launches the backfills.
  if (backfills_launched_.load()) {
    ScheduleBackfillRetry(0ms);
  }
}

void TabletVectorIndexes::ScheduleBackfillRetry(std::chrono::steady_clock::duration delay) {
  if (!scheduler_) {
    // No tablet peer, so no scheduler: only tests that drive a bare tablet get here.
    LOG_WITH_PREFIX_AND_FUNC(WARNING) << "Scheduler is not set, backfill retry skipped";
    return;
  }
  backfill_retry_pending_.store(true, std::memory_order_release);
  // A single retry covers every index of the tablet, so replacing the pending one is enough.
  std::lock_guard lock(backfill_retry_mutex_);
  backfill_retry_task_.Schedule([this](const Status& status) {
    if (!status.ok()) {
      VLOG_WITH_PREFIX_AND_FUNC(1) << "Backfill retry cancelled: " << status;
      return;
    }
    LaunchBackfillsIfNecessary();
  }, delay);
}

void TabletVectorIndexes::StopBackfillRetry() {
  {
    std::lock_guard lock(backfill_retry_mutex_);
    backfill_retry_task_.StartShutdown();
  }
  // A running retry can ask for another one, taking backfill_retry_mutex_, so wait for it outside
  // the mutex. Scheduling is disabled by StartShutdown above, so that request is a no-op.
  backfill_retry_task_.CompleteShutdown();
}

void TabletVectorIndexes::StartShutdown() {
  auto scope = shutdown_controller_.StartShutdown();
  if (!scope) {
    LOG_IF_WITH_PREFIX(DFATAL, !scope.status().IsShutdownInProgress()) << scope.status();
    return;
  }

  // Trigger vector indexes shutting down so they release ScopedRWOperation instances before
  // RocksDB shutdown. The list stays intact until CompleteShutdown, so callers racing shutdown
  // still observe the real indexes instead of an empty list.
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& index : *list) {
    index->StartShutdown();
  }
}

void TabletVectorIndexes::WaitPendingDestroys() {
  pending_destroys_->Wait();
}

void TabletVectorIndexes::CompleteShutdown(std::vector<std::string>& out_paths) {
  auto scope = shutdown_controller_.CompleteShutdown();
  if (!scope) {
    LOG_IF_WITH_PREFIX(DFATAL, !scope.status().IsShutdownInProgress()) << scope.status();
    return;
  }

  // A destroy uses the tablet and its DBs, and a restore can bring the storage of its index back.
  pending_destroys_->Wait();

  docdb::DocVectorIndexesPtr list;
  {
    std::lock_guard lock(vector_indexes_mutex_);
    list.swap(vector_indexes_list_);
    vector_indexes_map_.clear();
    has_vector_indexes_.store(false, std::memory_order_release);
  }

  if (!list) {
    return;
  }

  // TODO(vector_index) It could happen that there are external references to vector index.
  // Wait actual shutdown.
  for (auto& index : *list) {
    out_paths.push_back(index->path());
    index->CompleteShutdown();
  }
}

docdb::DocVectorIndexPtr TabletVectorIndexes::IndexForTableUnlocked(const TableId& table_id) const {
  auto it = vector_indexes_map_.find(table_id);
  if (it != vector_indexes_map_.end()) {
    return it->second;
  }

  LOG_WITH_PREFIX_AND_FUNC(DFATAL)
      << "Vector index query but don't have vector index for "
      << table_id << ", all vector indexes: "
      << CollectionToString(vector_indexes_map_, [](const auto& pair) { return pair.first; });
  return nullptr;
}

docdb::DocVectorIndexPtr TabletVectorIndexes::IndexForTable(const TableId& table_id) const {
  SharedLock lock(vector_indexes_mutex_);
  return IndexForTableUnlocked(table_id);
}


VectorIndexList TabletVectorIndexes::Collect(const std::vector<TableId>& table_ids) {
  if (!has_vector_indexes_.load(std::memory_order_acquire)) {
    return VectorIndexList();
  }

  if (table_ids.empty()) {
    return List();
  }

  auto result = std::make_shared<docdb::DocVectorIndexes>();
  result->reserve(table_ids.size());
  {
    SharedLock lock(vector_indexes_mutex_);
    for (const auto& table_id : table_ids) {
      auto index = IndexForTableUnlocked(table_id);
      if (!index) {
        return VectorIndexList();
      }
      result->push_back(std::move(index));
    }
  }
  return VectorIndexList(std::move(result));
}

VectorIndexList TabletVectorIndexes::List() const {
  if (!has_vector_indexes_.load(std::memory_order_acquire)) {
    return VectorIndexList();
  }
  SharedLock lock(vector_indexes_mutex_);
  return VectorIndexList(vector_indexes_list_);
}

bool TabletVectorIndexes::HasActiveBackfill() const {
  auto list = List();
  if (!list) {
    return false;
  }
  for (const auto& index : *list) {
    if (index->IsDeactivated()) {
      continue;
    }
    auto done = index->BackfillDone();
    if (!done.ok() || !*done) {
      return true;
    }
  }
  return false;
}

HybridTime TabletVectorIndexes::AllowedHistoryCutoff() const {
  auto result = HybridTime::kMax;
  auto list = List();
  if (!list) {
    return result;
  }
  for (const auto& index : *list) {
    if (index->IsDeactivated()) {
      continue;
    }
    auto done = index->BackfillDone();
    if (done.ok() && *done) {
      continue;
    }
    // That history is already gone, and a relaunch reads at the same backfill time.
    if (!done.ok() && done.status().IsSnapshotTooOld()) {
      continue;
    }
    // Other failed backfills hold the history too: LaunchBackfillsIfNecessary, e.g. on restart,
    // relaunches them at the same backfill time.
    result.MakeAtMost(index->hybrid_time());
  }
  return result;
}

void TabletVectorIndexes::RefreshDeactivation() {
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& index : *list) {
    auto table_info = metadata().GetTableInfo(index->table_id());
    if (!table_info.ok()) {
      LOG_WITH_PREFIX_AND_FUNC(DFATAL)
          << "Failed to obtain table info for " << AsString(*index) << ": "
          << table_info.status();
      continue;
    }
    auto deactivated_ht = (**table_info).vector_index_deactivated_ht;
    if (deactivated_ht != index->deactivated_hybrid_time()) {
      VLOG_WITH_PREFIX(1)
          << "Vector index " << index->table_id() << " deactivated hybrid time: "
          << index->deactivated_hybrid_time() << " -> " << deactivated_ht;
      index->SetDeactivatedHybridTime(deactivated_ht);
    }
  }
  FlushDeactivated();
}

void TabletVectorIndexes::FlushDeactivated() {
  if (FLAGS_TEST_skip_flush_deactivated_vector_indexes) {
    return;
  }
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& index : *list) {
    if (index->IsDeactivated() &&
        index->GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue) ==
            storage::FlushAbility::kHasNewData) {
      WARN_NOT_OK(index->Flush(), Format("Flush deactivated vector index $0", index->table_id()));
    }
  }
}

void TabletVectorIndexes::AdvanceDeactivatedFlushedOpIds(const OpId& op_id) {
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& index : *list) {
    if (!index->IsDeactivated()) {
      continue;
    }
    auto flushed = index->GetFlushedFrontier();
    if (flushed && flushed->op_id() >= op_id) {
      continue;
    }
    auto advanced = index->AdvanceFlushedOpId(op_id);
    if (!advanced.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to advance flushed OpId of deactivated vector index " << index->table_id()
          << " to " << op_id << ": " << advanced.status();
      continue;
    }
    VLOG_WITH_PREFIX(2)
        << "Deactivated vector index " << index->table_id() << " flushed OpId "
        << (flushed ? flushed->op_id() : OpId()) << " -> " << op_id
        << (*advanced ? "" : " skipped, unflushed data");
  }
}

uint64_t TabletVectorIndexes::MaxPersistedSplitGeneration() const {
  auto list = List();
  if (!list) {
    return 0;
  }

  uint64_t result = 0;
  for (const auto& index : *list) {
    result = std::max(result, index->split_generation());
  }
  return result;
}

bool TabletVectorIndexes::ParentDataCompacted() const {
  if (TEST_vector_index_force_parent_data_not_compacted) {
    return false;
  }
  return List().ParentDataCompacted();
}

bool TabletVectorIndexes::PostSplitCompactionRequired() const {
  return FLAGS_vector_index_include_into_post_split_compaction && !ParentDataCompacted();
}

void TabletVectorIndexes::FillBackfillStatus(TabletStatusPB& tablet_status) {
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& index : *list) {
    auto done = index->BackfillDone();
    if (!done.ok()) {
      auto& failure = *tablet_status.add_vector_index_failed_backfills();
      failure.set_table_id(index->table_id());
      StatusToPB(done.status(), failure.mutable_status());
    } else if (*done) {
      tablet_status.add_vector_index_finished_backfills(index->table_id());
    }
  }
  VLOG_WITH_PREFIX_AND_FUNC(4)
      << "finished: " << AsString(tablet_status.vector_index_finished_backfills())
      << ", failed: " << AsString(tablet_status.vector_index_failed_backfills());
}

Status TabletVectorIndexes::ModifyFlushedFrontier(
    const docdb::ConsensusFrontier& frontier, rocksdb::FrontierModificationMode mode) {
  auto list = List();
  if (!list) {
    return Status::OK();
  }
  for (const auto& vector_index : *list) {
    // An index already flushed at the OpId was stamped with it, e.g. by a restore through
    // docdb::ForceVectorIndexStorageOpId before opening it. No write is assigned the OpId of a
    // truncate or a restore. Each stamp flushes and waits, so it is not repeated.
    auto flushed_frontier = vector_index->GetFlushedFrontier();
    if (flushed_frontier && flushed_frontier->op_id() == frontier.op_id()) {
      VLOG_WITH_PREFIX(1)
          << "Vector index " << vector_index->table_id() << " already flushed at "
          << frontier.op_id();
      continue;
    }
    LOG_WITH_PREFIX(INFO)
        << "Stamping flushed frontier of vector index " << vector_index->table_id() << ": "
        << frontier.ToString() << ", mode: " << mode;
    RETURN_NOT_OK(vector_index->ModifyFlushedFrontier(frontier, mode));
  }
  return Status::OK();
}

void TabletVectorIndexes::FillPersistentStates(
    boost::container::small_vector_base<VectorIndexPersistentState>& out,
    bool invalid_if_no_new_data) {
  out.clear();
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& vector_index : *list) {
    // An invalid hybrid time gives no backfill boundary, so kMin keeps every op for the index.
    auto hybrid_time = vector_index->hybrid_time();
    out.push_back(VectorIndexPersistentState {
      .op_id = MaxPersistentOpIdForDb(
          vector_index.get(), invalid_if_no_new_data,
          storage::IncludeMemTableWithoutEntries::kTrue),
      .hybrid_time = hybrid_time.is_valid() ? hybrid_time : HybridTime::kMin,
    });
  }
}

void TabletVectorIndexes::FillMinSchemaVersion(
    docdb::CotableSchemaVersionMap* min_schema_versions) const {
  auto list = List();
  if (!list) {
    return;
  }
  for (const auto& vector_index : *list) {
    auto smallest = vector_index->GetInMemoryFrontier(storage::UpdateUserValueType::kSmallest);
    if (smallest) {
      down_cast<docdb::ConsensusFrontier&>(*smallest).MakeExternalSchemaVersionsAtMost(
          min_schema_versions);
    }
  }
}

// TODO(vector_index): Shifts the positions of the later indexes, which docdb::StorageSet uses to
// address them. See the TODO there.
docdb::DocVectorIndexPtr TabletVectorIndexes::RemoveTableFromList(const TableId& table_id) {
  if (!vector_indexes_list_) {
    return nullptr;
  }
  for (auto it = vector_indexes_list_->begin(); it != vector_indexes_list_->end(); ++it) {
    if ((**it).table_id() == table_id) {
      auto result = *it;
      auto& indexes = vector_indexes_list_;
      auto new_indexes = std::make_shared<docdb::DocVectorIndexes>();
      new_indexes->reserve(indexes->size() - 1);
      new_indexes->insert(new_indexes->end(), vector_indexes_list_->begin(), it);
      new_indexes->insert(new_indexes->end(), ++it, vector_indexes_list_->end());
      indexes = std::move(new_indexes);
      return result;
    }
  }
  return nullptr;
}

Result<std::function<void()>> TabletVectorIndexes::Remove(const TableId& table_id) {
  VLOG_WITH_FUNC(2) << "table_id: " << table_id;
  docdb::DocVectorIndexPtr index;
  // Not an early return: has_vector_indexes_ stays false when the only vector index of the tablet
  // was skipped, whose storage still has to be destroyed.
  if (has_vector_indexes_.load()) {
    UniqueLock lock(vector_indexes_mutex_);
    auto it = vector_indexes_map_.find(table_id);
    if (it != vector_indexes_map_.end()) {
      index = RemoveTableFromList(table_id);
      RSTATUS_DCHECK(
          index != nullptr, IllegalState, "Index $0 present in map but missing in list", table_id);
      vector_indexes_map_.erase(it);
    }
  }
  if (index) {
    RETURN_NOT_OK(docdb::MarkRemovedVectorIndexStorage(env(), index->path()));
    index->StartDestroy();
    // The tablet shutdown stops only the listed indexes.
    return [this, index = std::move(index)]() mutable { ScheduleDestroy(std::move(index)); };
  }
  // Looked up now: the caller removes the table from the metadata before completing the removal.
  auto table_info = metadata().GetTableInfo(table_id);
  if (table_info.ok() && (*table_info)->NeedVectorIndex()) {
    auto storage_dir =
        metadata().vector_index_dir((*table_info)->index_info->vector_idx_options());
    if (env().DirExists(storage_dir)) {
      // Unlike the deletion, not best effort: without the mark, a replayed re-add of the index
      // would use this storage.
      RETURN_NOT_OK(docdb::MarkRemovedVectorIndexStorage(env(), storage_dir));
    }
  }
  return [this, info = table_info.ok() ? *table_info : nullptr] {
    DestroySkippedIndexStorage(info);
  };
}

void TabletVectorIndexes::DestroySkippedIndexStorage(const TableInfoPtr& table_info) {
  // An index skipped by DoCreateIndex (its column missing from the schema) can still have storage
  // on disk, e.g. written before a PITR restore removed the column. DeleteTabletData only cleans up
  // indexes still listed in the metadata (#35063).
  if (!table_info || !table_info->NeedVectorIndex()) {
    return;
  }
  auto storage_dir = metadata().vector_index_dir(table_info->index_info->vector_idx_options());
  if (env().DirExists(storage_dir)) {
    LOG_WITH_PREFIX(INFO)
        << "Destroying storage of not instantiated vector index " << table_info->table_id
        << " at " << storage_dir;
  }
  // Leak the directory rather than fail the apply, which would fail the tablet.
  auto status = docdb::DeleteVectorIndexStorage(env(), storage_dir);
  LOG_IF_WITH_PREFIX(WARNING, !status.ok())
      << "Failed to destroy storage of vector index " << table_info->table_id << " at "
      << storage_dir << ": " << status;
}

void TabletVectorIndexes::ScheduleDestroy(docdb::DocVectorIndexPtr index) {
  // Not the insert pool, whose queued tasks Destroy waits for. In this one, Destroy waits only for
  // a running obsolete file removal.
  pending_destroys_->Add(
      std::move(index), *thread_pool_provider_(VectorIndexThreadPoolType::kBackground),
      LogPrefix());
}

Result<VectorIndexCheckResultPB> TabletVectorIndexes::Check(
    const TableId& index_table_id, size_t max_inconsistencies, CoarseTimePoint deadline) {
  // Not IndexForTable, which DFATALs on an unknown index, while this id comes from the RPC.
  docdb::DocVectorIndexPtr vector_index;
  {
    SharedLock lock(vector_indexes_mutex_);
    auto it = vector_indexes_map_.find(index_table_id);
    SCHECK_FORMAT(
        it != vector_indexes_map_.end(), NotFound, "Vector index $0 not found", index_table_id);
    vector_index = it->second;
  }
  return CheckVectorIndex(tablet(), *vector_index, max_inconsistencies, deadline);
}

HybridTime TabletVectorIndexes::MinRunningHybridTime() const {
  auto* participant = tablet().transaction_participant();
  if (!participant) {
    return HybridTime::kMax;
  }

  // The participant does not track the transactions replicated to an xCluster target. Such a
  // transaction is applied from its external intents when its apply record arrives, and they are
  // deleted after the regular DB write of the apply, so the iterator created after this check
  // sees the records of the transactions whose external intents are gone. The external intents
  // of a transaction aborted on the source are kept for at least external_intent_cleanup_secs,
  // until an intents DB compaction removes them.
  auto has_external_intents = tablet().HasExternalIntents();
  if (!has_external_intents.ok()) {
    LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !has_external_intents.status().IsShutdownInProgress())
        << "Failed to look for external intents: " << has_external_intents.status();
    return HybridTime::kMin;
  }

  if (*has_external_intents) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << "External intents present";
    return HybridTime::kMin;
  }

  // Invalid until the transactions are loaded, any of them could be applied later.
  return participant->MinRunningHybridTime().GetValueOr(HybridTime::kMin);
}

bool TabletVectorIndexes::ShouldKeepTableTombstone(
    Slice table_key_prefix, HybridTime hybrid_time) const {
  auto list = List();
  if (!list) {
    return false;
  }
  // Read before the indexes: a transaction applied in between is then seen by one of the checks,
  // since the apply inserts its vectors before the participant drops it.
  auto min_running = MinRunningHybridTime();
  bool has_index = false;
  for (const auto& index : *list) {
    if (index->indexed_table_key_prefix().empty() || !index->IsIndexedTableKey(table_key_prefix)) {
      continue;
    }
    // Invalid without vectors.
    auto min_vector_time = index->MinVectorHybridTime();
    if (min_vector_time && min_vector_time <= hybrid_time) {
      return true;
    }
    has_index = true;
  }
  // A transaction that is not applied yet started above the min running hybrid time, so it
  // commits, and so writes vectors, above it too. The compaction itself keeps the tombstones above
  // the running transactions of the participant, but does not know about external intents or
  // transactions which are not loaded yet, see MinRunningHybridTime.
  return has_index && hybrid_time >= min_running;
}

Result<docdb::IntentAwareIteratorWithBounds> TabletVectorIndexes::CreateVectorMetadataIterator(
    const ReadHybridTime& read_ht, docdb::DocDBStatistics* statistics) const {
  static std::array<char, 2> upper_bound {
      dockv::KeyEntryTypeAsChar::kVectorIndexMetadata,
      dockv::KeyEntryTypeAsChar::kMaxByte
  };

  docdb::ReadOperationData read_operation_data;
  RETURN_NOT_OK(tablet().GetSafeTimeReadOperationData(read_ht, read_operation_data));
  read_operation_data.statistics = statistics;

  // Reverse mappings are not intent tracked: a concurrent DELETE writes its tombstone at intent
  // apply time, potentially in the middle of a vector index search. Fast next skips sequence
  // number filtering and could expose such a tombstone to ybctid resolution while the search
  // filter saw the live mapping, failing the search with "Vector not found". kNoFastNext keeps
  // all reads on the iterator's creation-time snapshot; row visibility is still decided by the
  // intent-aware fetch of the returned ybctids.
  // TODO(vector_index): do we need to specify bloom filter options?
  auto iter = docdb::CreateIntentAwareIterator(
      tablet().doc_db().FromRegularUnbounded(), docdb::BloomFilterOptions::Inactive(),
      rocksdb::kDefaultQueryId, TransactionOperationContext{}, read_operation_data,
      /* file_filter = */ nullptr, /* iterate_upper_bound = */ nullptr,
      docdb::IntentAwareIteratorFlag::kNoFastNext);
  auto bounds = std::make_unique<docdb::IntentAwareIteratorBoundsScope>(
      Slice{&dockv::KeyEntryTypeAsChar::kVectorIndexMetadata, 1}, Slice{upper_bound}, iter.get()
  );

  return docdb::IntentAwareIteratorWithBounds { std::move(iter), std::move(bounds) };
}

Status VectorIndexList::WaitForFlush() {
  if (!list_) {
    return Status::OK();
  }

  Status result;
  for (const auto& index : *list_) {
    auto status = index->WaitForFlush();
    if (result.ok()) {
      result = status;
    }
  }

  return result;
}

Status VectorIndexList::Flush() {
  if (!list_) {
    return Status::OK();
  }

  Status result;
  for (const auto& index : *list_) {
    auto status = index->Flush();
    if (status.ok()) {
      continue;
    }
    status = status.CloneAndPrepend(Format("Flush vector index $0", index->table_id()));
    // Only a drop shuts down a single index, and a dropped index's rows are not needed. Tablet
    // shutdown stops every index, and Tablet::Flush reports it. A flush executor that is shutting
    // down fails WaitForFlush instead.
    if (status.IsShutdownInProgress()) {
      LOG(INFO) << status;
      continue;
    }
    LOG(WARNING) << status;
    if (result.ok()) {
      result = std::move(status);
    }
  }

  return result;
}

void VectorIndexList::EnableAutoCompactions() {
  if (!list_) {
    return;
  }

  for (const auto& index : *list_) {
    index->EnableAutoCompactions();
  }
}

void VectorIndexList::Compact(rocksdb::CompactionReason reason) {
  if (!list_) {
    return;
  }

  const auto post_split = reason == rocksdb::CompactionReason::kPostSplitCompaction;
  if (post_split && TEST_skip_vector_index_post_split_compaction) {
    LOG(INFO) << "Skipping vector index post split compaction due to "
                 "TEST_skip_vector_index_post_split_compaction";
    return;
  }

  for (const auto& index : *list_) {
    if (post_split && index->ParentDataCompacted()) {
      LOG(INFO) << index->ToString()
                << ": ignoring post split compaction as parent data have already been compacted";
      continue;
    }
    WARN_NOT_OK(index->Compact(), "Compact vector index");
  }
}

Status VectorIndexList::WaitForCompaction() {
  if (!list_) {
    return Status::OK();
  }

  for (const auto& index : *list_) {
    RETURN_NOT_OK(index->WaitForCompaction());
  }

  return Status::OK();
}

bool VectorIndexList::ParentDataCompacted() const {
  if (!list_) {
    return true;
  }

  return std::ranges::all_of(*list_, [](const auto& index) {
    return index->ParentDataCompacted();
  });
}

uint64_t VectorIndexList::OnDiskSize() const {
  if (!list_) {
    return 0;
  }

  uint64_t result = 0;
  for (const auto& index : *list_) {
    result += index->OnDiskSize();
  }

  return result;
}

std::string VectorIndexList::ToString() const {
  return list_ ? AsString(*list_) : AsString(list_);
}

}  // namespace yb::tablet
