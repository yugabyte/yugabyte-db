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

#include "yb/vector_index/vector_lsm.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <queue>
#include <thread>

#include <boost/function.hpp>
#include <boost/intrusive/list.hpp>

#include "yb/ash/wait_state.h"

#include "yb/gutil/strings/human_readable.h"

#include "yb/rpc/thread_pool.h"

#include "yb/storage/frontier.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/path_util.h"
#include "yb/util/priority_thread_pool.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_format.h"
#include "yb/util/strand.h"
#include "yb/util/sync_point.h"
#include "yb/util/tsan_util.h"
#include "yb/util/unique_lock.h"

#include "yb/vector_index/vector_lsm_metadata.h"
#include "yb/vector_index/vector_payload_map.h"

using namespace std::literals;
using namespace yb::size_literals;

DEFINE_NON_RUNTIME_uint32(vector_index_concurrent_reads, 0,
    "Max number of concurrent reads on vector index chunk. 0 - use number of CPUs for it");

DEFINE_RUNTIME_uint64(vector_index_task_size, 16,
    "Number of vectors in a single insert subtask for vector index. "
    "When the number of elements in the batch is more than this times the task "
    "size multiple tasks will be used to insert batch.");

DEFINE_RUNTIME_uint64(vector_index_max_insert_tasks, 1000,
    "Limit for number of insert subtask for vector index backfill and for the writes replayed by "
    "tablet bootstrap. When this limit is reached, such inserts are blocked until necessary amount "
    "of tasks is released. Inserts of writes applied through Raft do not wait and are not "
    "limited by it, see vector_index_insert_tasks_soft_limit_percentage.");

DEFINE_RUNTIME_uint32(vector_index_insert_tasks_soft_limit_percentage, 50,
    "Percentage of vector_index_max_insert_tasks at which the tablet leader rejects new YSQL "
    "writes that can insert into a vector index, and the xCluster writes to its tablet, with a "
    "retryable error, until the insert tasks of writes to the index drop below it. It does not "
    "limit what followers queue, nor the "
    "applies of transactions admitted before the limit was reached. 0 disables the rejection.");
DEFINE_validator(vector_index_insert_tasks_soft_limit_percentage, FLAG_RANGE_VALIDATOR(0, 100));

DEFINE_RUNTIME_uint64(vector_index_max_merge_tasks, 100,
    "Limit for number of merge subtasks for vector index compaction. "
    "The same thread pool as for inserts is used to run merge tasks. "
    "Set to 0 to disable usage of insert thread pool for merge tasks.");

DEFINE_RUNTIME_uint64(vector_index_task_pool_size, 1000,
    "Pool size of insert subtasks for vector index. "
    "Pool is just used to avoid memory allocations and does not limit the total "
    "number of tasks.");

DEFINE_RUNTIME_uint64(vector_index_compaction_always_include_size_threshold, 64_MB,
    "Always include chunks of smaller or equal size in a compaction by size ratio.");

DEFINE_RUNTIME_uint64(vector_index_initial_chunk_size, 100000,
    "Number of vectors in a vector index mutable chunk, the in-memory chunk new vectors are "
    "inserted into. The chunk takes the smaller of this and the number of vectors that fit into "
    "`vector_index_initial_chunk_memstore_size_mb`; 0 means no limit by the number of vectors, "
    "and with both at 0 a chunk is sized to the batch inserted into it. An insert that "
    "specifies its own chunk size, as backfill does, uses that instead. A single insert batch "
    "with more vectors gets a chunk of its own size.");

DEFINE_RUNTIME_uint64(vector_index_initial_chunk_memstore_size_mb, 256,
    "In-memory size in megabytes of a vector index mutable chunk, converted to a number of "
    "vectors from the index's per-vector memory estimate. 0 means no limit. An insert that "
    "specifies its own chunk size, as backfill does, uses that instead. A single insert batch "
    "that does not fit gets a chunk of its own size.");

DEFINE_RUNTIME_uint64(vector_index_compaction_chunk_max_memstore_size_mb, 0,
    "Maximum in-memory size in megabytes for a single output chunk built during Vector LSM "
    "compaction. 0 means no limit (single output chunk). When non-zero, this flag takes priority "
    "over `vector_index_compaction_chunk_max_memstore_size_percentage`.");

DEFINE_RUNTIME_uint32(vector_index_compaction_chunk_max_memstore_size_percentage, 60,
    "Maximum in-memory size for a single output chunk built during Vector LSM "
    "compaction, as a percentage of the vector index block cache capacity. "
    "0 means no limit (single output chunk). Values above 100 are treated as 100. "
    "Ignored when `vector_index_compaction_chunk_max_memstore_size_mb` is non-zero or "
    "concurrent compactions are allowed (`vector_index_num_compactions_limit` is not 1).");

// Renamed to the one-word "memstore" spelling to follow the wording of the existing gflags.
// The old names are accepted but their values are ignored: they are not expected to be used
// anywhere.
DEPRECATE_FLAG(uint64, vector_index_compaction_chunk_max_mem_store_size_mb, "10_2026");
DEPRECATE_FLAG(uint32, vector_index_compaction_chunk_max_mem_store_size_percentage, "10_2026");

DEFINE_RUNTIME_uint32(vector_index_num_compactions_limit, 1,
    "Number of vector index compaction per tserver. 0 - no limit per tserver.");

DEFINE_RUNTIME_int32(vector_index_compaction_priority_start_bound, 0,
    "Compaction task of Vector LSM that has number of chunk files less than specified will have "
    "priority 0. Set to -1 to use the value of 'compaction_priority_start_bound' flag.");

DEFINE_RUNTIME_int32(vector_index_compaction_priority_step_size, -1,
    "Compaction task of Vector LSM that has number of chunk files greater than "
    "vector_index_compaction_priority_start_bound will get 1 extra priority per every "
    "vector_index_compaction_priority_step_size files. Set to -1 to use the value of "
    "'compaction_priority_step_size' flag.");

DEFINE_RUNTIME_int32(vector_index_files_number_compaction_trigger, 5,
    "Number of files to trigger Vector LSM background compaction.");

DEFINE_RUNTIME_int32(vector_index_compaction_size_amp_max_percent, 200,
    "The max size amplification for vector index background compaction. "
    "Set to -1 to disable compactions by size amplification.");

DEFINE_RUNTIME_uint32(vector_index_compaction_size_amp_max_merge_width, 0,
    "The maximum number of chunks in a single background compaction by size amplification. "
    "0 - no limit.");

DEFINE_RUNTIME_int32(vector_index_compaction_size_ratio_percent, 20,
    "The percentage upto which chunks that are larger are include in vector index "
    "background compaction. Set to -100 to disable compactions by size ratio.");

DEFINE_RUNTIME_int32(vector_index_compaction_size_ratio_min_merge_width, 4,
    "The minimum number of chunks in a single background compaction by size ratio.");

DEFINE_RUNTIME_uint32(vector_index_compaction_size_ratio_max_merge_width, 0,
    "The maximum number of chunks in a single background compaction by size ratio. 0 - no limit.");

DEFINE_RUNTIME_bool(vector_index_dump_stats, false,
    "Whether to dump stats related to vector index search.");

DEFINE_RUNTIME_uint64(vector_index_max_manifest_updates, 100,
    "Once the manifest of a vector index holds this many updates since its last reset, it is "
    "rewritten as a single reset update in a new file. 0 means never.");

DEFINE_RUNTIME_bool(vector_index_enable_compactions, true,
    "Enable Vector LSM background compactions.");

DEFINE_RUNTIME_bool(vector_index_allow_parallel_compactions, false,
    "Allow running multiple compactions of the same vector LSM in parallel.");
TAG_FLAG(vector_index_allow_parallel_compactions, hidden);

DEFINE_test_flag(bool, vector_index_exact, false,
    "Use exact brute-force search in vector index to guarantee deterministic results.");

DEFINE_test_flag(bool, vector_index_skip_manifest_update_during_shutdown, false,
    "Whether VectorLSM manifest update should be skipped after shutdown has been initiated");

DEFINE_test_flag(bool, vector_index_insert_ineligible_vectors, false,
    "Insert ineligible vectors into vector indexes.");

DEFINE_test_flag(uint64, vector_index_delay_saving_first_chunk_ms, 0,
    "Delay saving the first chunk in VectorLSM for specified amount of milliseconds");

DECLARE_int32(compaction_priority_start_bound);
DECLARE_int32(compaction_priority_step_size);

namespace yb::vector_index {

namespace bi = boost::intrusive;

namespace {

YB_DEFINE_ENUM(ImmutableChunkState, (kInMemory)(kOnDisk)(kInManifest));
YB_DEFINE_ENUM(CompactionState, (kNone)(kCompacting)(kCompacted));
YB_DEFINE_ENUM(ManifestUpdateType, (kFull)(kActual));
// kCancelled stops allocations as kStopping does.
YB_DEFINE_ENUM(InsertRegistryState, (kRunning)(kStopping)(kCancelled));

Status DestroyedStatus() {
  return STATUS(ShutdownInProgress, "Vector LSM is destroyed");
}

// Resolves the max memstore size for a Vector LSM compaction output chunk from gflags.
// --vector_index_compaction_chunk_max_memstore_size_mb takes priority when non-zero.
// Otherwise --vector_index_compaction_chunk_max_memstore_size_percentage of block_cache_capacity
// is used when --vector_index_num_compactions_limit is 1 (meaning no concurrent compactions).
// Returned bytes == 0 means no limit.
struct CompactionChunkMemStoreLimit {
  size_t bytes = 0;
  std::string description = "-";
};

CompactionChunkMemStoreLimit GetCompactionChunkMaxMemStoreBytes(size_t block_cache_capacity) {
  const auto max_memstore_size_mb = FLAGS_vector_index_compaction_chunk_max_memstore_size_mb;
  if (max_memstore_size_mb) {
    return {
      .bytes = max_memstore_size_mb * 1_MB,
      .description = Format("$0 MB", max_memstore_size_mb),
    };
  }

  // Concurrent compactions disable the percentage limit (no automatic budget).
  // Users should set --vector_index_compaction_chunk_max_memstore_size_mb.
  if (FLAGS_vector_index_num_compactions_limit != 1) {
    LOG_IF(WARNING, FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage != 0)
        << "vector_index_compaction_chunk_max_memstore_size_percentage is ignored because "
        << "concurrent vector index compactions are allowed; set "
        << "vector_index_compaction_chunk_max_memstore_size_mb";
    return {.description = "- (percentage disabled by concurrent compactions)"};
  }

  auto percentage = FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage;
  if (percentage > 100) {
     LOG(WARNING) << "Setting vector_index_compaction_chunk_max_memstore_size_percentage to 100";
     percentage = 100;
  }

  const size_t bytes = block_cache_capacity * percentage / 100;
  if (!bytes) {
    return {};
  }
  return {
    .bytes = bytes,
    .description = Format(
        "$0% of block cache ($1)", percentage,
        HumanReadableNumBytes::ToString(block_cache_capacity)),
  };
}

// While mutable chunk is running, this value is added to num_tasks.
// During stop, we decrease num_tasks by this value. So zero num_tasks means that mutable chunk
// is stopped.
constexpr size_t kRunningMark = 1e18;

std::string GetChunkPath(
    const std::string& storage_dir, const std::string& extension, uint64_t chunk_serial_no) {
  return JoinPathSegments(storage_dir, Format("vectorindex_$0$1", chunk_serial_no, extension));
}

template<IndexableVectorType Vector,
         ValidDistanceResultType DistanceResult>
std::string GetChunkPath(
    const VectorLSMOptions<Vector, DistanceResult>& options, uint64_t chunk_serial_no) {
  return GetChunkPath(options.storage_dir, options.file_extension, chunk_serial_no);
}

size_t MaxConcurrentReads() {
  auto max_concurrent_reads = FLAGS_vector_index_concurrent_reads;
  // Auto: use all CPUs, but cap under sanitizers (see SanitizerCappedConcurrency) so per-chunk
  // search concurrency does not saturate an instrumented machine.
  return max_concurrent_reads == 0 ? SanitizerCappedConcurrency() : max_concurrent_reads;
}

int32_t CompactionPriorityStartBound() {
  const auto start_bound = FLAGS_vector_index_compaction_priority_start_bound;
  return start_bound >= 0 ? start_bound : FLAGS_compaction_priority_start_bound;
}

int32_t CompactionPriorityStepSize() {
  const auto step_size = FLAGS_vector_index_compaction_priority_step_size;
  return step_size >= 0 ? step_size : FLAGS_compaction_priority_step_size;
}

// Unless canceled, marks the files of `chunks` obsolete on scope exit and releases the chunks,
// which hands the files to the obsolete file remover: for chunks saved to disk that never reached
// the manifest, nothing else would delete them.
template <class ChunkPtrs>
auto MarkChunkFilesObsoleteOnExit(ChunkPtrs& chunks) {
  return CancelableScopeExit([&chunks] {
    for (const auto& chunk : chunks) {
      if (chunk->file) {
        chunk->file->MarkObsolete();
      }
    }
    chunks.clear();
  });
}

// Returns the earliest hybrid time of deletions, kMax when empty.
HybridTime MinDeletionHybridTime(std::span<const VectorLSMDeletion> deletions) {
  auto result = HybridTime::kMax;
  for (const auto& deletion : deletions) {
    result.MakeAtMost(deletion.hybrid_time);
  }
  return result;
}

// See VectorLSMChunkPB.
struct VectorLSMChunkHybridTimes {
  // Invalid without vectors, so above any time a deletion is at.
  HybridTime min_vector;
  HybridTime deletions_applied = HybridTime::kMin;
  // Invalid when not set, so above any time.
  HybridTime filter = HybridTime::kInvalid;

  // 0, when unknown, is kMin: the chunk could have any vector, and has every deletion.
  static VectorLSMChunkHybridTimes FromPB(const VectorLSMChunkPB& pb) {
    return VectorLSMChunkHybridTimes {
      .min_vector = HybridTime(pb.min_vector_hybrid_time()),
      .deletions_applied = HybridTime(pb.deletions_applied_hybrid_time()),
      .filter = pb.hybrid_time_filter()
          ? HybridTime(pb.hybrid_time_filter()) : HybridTime::kInvalid,
    };
  }

  void ToPB(VectorLSMChunkPB& pb) const {
    pb.set_min_vector_hybrid_time(min_vector.ToUint64());
    pb.set_deletions_applied_hybrid_time(deletions_applied.ToUint64());
    pb.set_hybrid_time_filter(filter ? filter.ToUint64() : 0);
  }

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(min_vector, deletions_applied, filter);
  }
};

size_t SizeRatioCompactionMinMergeWidth() {
  const auto width = make_unsigned(FLAGS_vector_index_compaction_size_ratio_min_merge_width);
  return std::max<size_t>(width, 2); // Must be at least two chunks.
}

size_t SizeRatioCompactionMaxMergeWidth() {
  auto width = FLAGS_vector_index_compaction_size_ratio_max_merge_width;
  if (width == 0) {
    width = std::numeric_limits<decltype(width)>::max();
  }

  // Should not be lower than min merge width.
  return std::max<size_t>(width, SizeRatioCompactionMinMergeWidth());
}

size_t SizeAmpCompactionMinMergeWidth() {
  return 2; // Must be at least two chunks.
}

size_t SizeAmpCompactionMaxMergeWidth() {
  auto width = FLAGS_vector_index_compaction_size_amp_max_merge_width;
  if (width == 0) {
    width = std::numeric_limits<decltype(width)>::max();
  }

  // Should not be lower than min merge width.
  return std::max<size_t>(width, SizeAmpCompactionMinMergeWidth());
}

size_t FilesNumberCompactionTrigger() {
  return make_unsigned(FLAGS_vector_index_files_number_compaction_trigger);
}

template<typename Tasks>
bool ContainsTask(const Tasks& tasks, CompactionType type) {
  return std::ranges::any_of(tasks, [type](auto&& task){ return task->compaction_type() == type; });
}

// Whether the vector with the payload, of a chunk with the hybrid time filter, was written above
// it, so search and compaction drop it, see VectorLSMChunkPB::hybrid_time_filter.
Result<bool> AboveHybridTimeFilter(
    const VectorWriteTimeExtractor& write_time_extractor, HybridTime hybrid_time_filter,
    Slice payload) {
  if (!hybrid_time_filter || !write_time_extractor) {
    return false;
  }
  auto write_time = VERIFY_RESULT(write_time_extractor(payload));
  return write_time && write_time > hybrid_time_filter;
}

// The filter of a search in a chunk with the hybrid time filter: filter, without the vectors
// AboveHybridTimeFilter drops. The first failure to get a write time is saved to status.
VectorFilter ApplyHybridTimeFilter(
    std::reference_wrapper<const VectorWriteTimeExtractor> write_time_extractor,
    HybridTime hybrid_time_filter, std::reference_wrapper<const VectorFilter> filter,
    Status* status) {
  return [write_time_extractor, hybrid_time_filter, filter, status](
      const VectorId& vector_id, Slice payload) {
    auto above = AboveHybridTimeFilter(write_time_extractor, hybrid_time_filter, payload);
    if (!above.ok()) {
      if (status->ok()) {
        *status = above.status();
      }
      return false;
    }
    return !*above && (!filter.get() || filter(vector_id, payload));
  };
}

// Collapses neighbouring frontiers only chunks, as VectorLSM::MergeFrontiersOnlyChunks does,
// applying the older frontiers first. Chunks are ordered by order_no.
template <class Chunks>
Chunks CollapseFrontiersOnlyChunks(Chunks&& chunks) {
  Chunks result;
  result.reserve(chunks.size());
  for (auto& chunk : chunks) {
    if (chunk->IsFrontiersOnly() && !result.empty() && result.back()->IsFrontiersOnly()) {
      auto& previous = result.back();
      storage::UpdateFrontiers(previous->applied_frontiers, *chunk->applied_frontiers);
      chunk->applied_frontiers = std::move(previous->applied_frontiers);
      previous = std::move(chunk);
    } else {
      result.push_back(std::move(chunk));
    }
  }
  return result;
}

// Makes update a reset of the chunks in the manifest, except the excluded ones. Calls exclude on
// every chunk, in order.
template <class Chunks, class Exclude>
void AddManifestChunksToReset(const Chunks& chunks, Exclude&& exclude, VectorLSMUpdatePB& update) {
  update.set_reset(true);
  for (const auto& chunk : chunks) {
    if (!exclude(chunk) && chunk->IsInManifest()) {
      chunk->AddToUpdate(update);
    }
  }
}

} // namespace

MonoDelta TEST_sleep_after_saving_chunk;
MonoDelta TEST_sleep_during_flush;
MonoDelta TEST_sleep_on_merged_chunk_populated;

class VectorLSMFileMetaData final {
 public:
  VectorLSMFileMetaData(uint64_t serial_no, const VectorLSMChunkFileSizes& file_sizes)
      : serial_no_(serial_no), file_sizes_(file_sizes)
  {}

  uint64_t serial_no() const {
    return serial_no_;
  }

  uint64_t size_on_disk() const {
    return file_sizes_.index_file;
  }

  // Size of the vector payload file, 0 when the chunk has no payload file.
  uint64_t payload_size_on_disk() const {
    return file_sizes_.payload_file;
  }

  uint64_t total_size_on_disk() const {
    return file_sizes_.total();
  }

  const VectorLSMChunkFileSizes& file_sizes() const {
    return file_sizes_;
  }

  bool IsObsolete() const {
    return obsolete_.load(std::memory_order::acquire);
  }

  void MarkObsolete() {
    obsolete_.store(true, std::memory_order::release);
  }

  std::string ToString() const {
    return YB_CLASS_TO_STRING(serial_no, file_sizes);
  }

 private:
  const uint64_t serial_no_;
  const VectorLSMChunkFileSizes file_sizes_;
  std::atomic<bool> obsolete_ = { false };
};

// Removes the files of obsolete chunks in background. Shared with the file metadata deleters,
// which hold it through a weak_ptr: the last reference to a compacted chunk can be dropped after
// the VectorLSM is gone, e.g. by a flush task that still runs after shutdown, and the deleter
// must not touch the VectorLSM then.
class VectorLSMFileRemover {
 public:
  // Copies what it needs instead of keeping a reference to the options: it can outlive the
  // VectorLSM that owns them, see above, and ~VectorLSM() resets options.thread_pool.
  template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
  VectorLSMFileRemover(Env& env, const VectorLSMOptions<Vector, DistanceResult>& options)
      : log_prefix_(options.log_prefix), env_(env), storage_dir_(options.storage_dir),
        file_extension_(options.file_extension), strand_(options.thread_pool) {}

  ~VectorLSMFileRemover() {
    // Required by ~Strand. A no-op if already shut down by VectorLSM::CompleteShutdown().
    strand_.Shutdown();
  }

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  // Queues the file for removal. The last reference to a compacted chunk can be dropped at any
  // time, e.g. by a search or by the flush task that saved the chunk (#35064).
  void Add(std::unique_ptr<VectorLSMFileMetaData>&& file) {
    // Sanity check, only obsolete files should be passed.
    DCHECK(file->IsObsolete());
    // After Shutdown() the task is aborted and the file is left on disk. Shutdown() also waits for
    // the running task, so a task does not outlive this object.
    const auto serial_no = file->serial_no();
    strand_.Enqueue(new StrandTaskWithErrorFunc(
        [this, file = std::move(file)] { RemoveFile(*file); },
        [this, serial_no](const Status& status) {
          LOG_WITH_PREFIX(INFO) << "Obsolete chunk " << serial_no << " left on disk: " << status;
        }));
  }

  // Waits for the running removal task, the files still queued are left on disk.
  void Shutdown() {
    strand_.Shutdown();
  }

 private:
  void RemoveFile(const VectorLSMFileMetaData& file) {
    auto path = GetChunkPath(storage_dir_, file_extension_, file.serial_no());
    if (!file.IsObsolete()) {
      LOG_WITH_PREFIX(DFATAL) << "Attempt to remove a non-obsolete file " << path;
      return;
    }

    // The payload file goes first: ListVectorLSMFiles() fails on a payload file without its
    // chunk file, while a chunk file without a payload file is a valid chunk without payloads.
    // TODO(vector_index): the chunk file could go first once the manifest records whether
    // the chunk has a payload file, see the TODO in GetChunkFileSize().
    if (file.payload_size_on_disk() > 0) {
      // Also delete the vector payload file, if the chunk has one (see VectorPayloadMap).
      DoRemoveFile(VectorIndexPayloadFilePath(path));
    }
    DoRemoveFile(path);
  }

  void DoRemoveFile(const std::string& path) {
    if (!env_.FileExists(path)) {
      LOG_WITH_PREFIX(WARNING) << "File does not exist " << path;
      return;
    }
    auto status = env_.DeleteFile(path);
    if (status.ok()) {
      LOG_WITH_PREFIX(INFO) << "Deleted file " << path;
    } else {
      LOG_WITH_PREFIX(DFATAL) << "Failed to delete file " << path << ", status: " << status;
    }
  }

  const std::string log_prefix_;
  Env& env_;
  const std::string storage_dir_;
  const std::string file_extension_;
  Strand strand_;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSMInsertRegistryBase;

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSMInsertTask :
    public rpc::ThreadPoolTask,
    public bi::list_base_hook<bi::link_mode<bi::normal_link>> {
 public:
  using InsertRegistry = VectorLSMInsertRegistryBase<Vector, DistanceResult>;
  using InsertCallback = boost::function<void(const Status&)>;
  using VectorIndexPtr = typename VectorLSM<Vector, DistanceResult>::VectorIndexPtr;
  using VectorWithDistance = typename VectorLSM<Vector, DistanceResult>::VectorWithDistance;
  using SearchHeap = std::priority_queue<VectorWithDistance>;

  void Bind(const VectorIndexPtr& index, std::shared_ptr<InsertRegistry> registry,
            InsertCallback insert_callback) {
    DCHECK(index);
    DCHECK(insert_callback);
    DCHECK(!index_);
    DCHECK(!insert_callback_);
    DCHECK(entries_.empty());

    index_ = index;
    registry_ = std::move(registry);
    insert_callback_ = std::move(insert_callback);
  }

  void set_epoch(uint64_t allocate_epoch) { epoch_ = allocate_epoch; }

  uint64_t epoch() const { return epoch_; }

  void set_waited_for_free_tasks(WaitForFreeTasks value) { waited_for_free_tasks_ = value; }

  WaitForFreeTasks waited_for_free_tasks() const { return waited_for_free_tasks_; }

  // Returns the memory the entry takes while queued.
  int64_t Add(VectorIndexEntry<Vector>&& entry) {
    entries_.push_back(std::move(entry));
    const auto& added = entries_.back();
    // sizeof(added) covers the payload when it is small enough to be stored inline.
    const int64_t bytes = sizeof(added) + added.vector.capacity() * sizeof(added.vector[0]) +
                          (added.payload.big() ? added.payload.capacity() : 0);
    queued_bytes_ += bytes;
    return bytes;
  }

  // Takes over the memory of the added entries, already consumed from mem_tracker, and releases it
  // when the task is done.
  void TakeQueuedMemory(const MemTrackerPtr& mem_tracker) {
    consumption_ = ScopedTrackedConsumption(mem_tracker, queued_bytes_, AlreadyConsumed::kTrue);
  }

  void Run() override {
    TEST_SYNC_POINT("VectorLSMInsertTask::Run:Begin");
    insert_callback_(DoInsert());
    insert_callback_ = {};
    TEST_SYNC_POINT("VectorLSMInsertTask::Run:End");
  }

  void Done(const Status&) override {
    std::shared_ptr<InsertRegistry> registry;
    // Released after the lock: a release can trigger a tcmalloc GC, while searches spin on mutex_.
    ScopedTrackedConsumption consumption;
    {
      std::lock_guard lock(mutex_);
      index_ = nullptr;
      registry = std::move(registry_);
      entries_.clear();
      consumption = std::move(consumption_);
      queued_bytes_ = 0;
    }

    // We are not really interested in the status as it could indicate shutting down
    // or abortion due to shutting down only. Make sure to unset done_callback_ before calling it.
    DCHECK(registry);
    registry->TaskDone(this);
  }

  // tenant_extractor is null when vectors have no tenants.
  Status Search(
      SearchHeap& heap, const Vector& query_vector, const SearchOptions& options,
      const VectorTenantExtractor& tenant_extractor) const {
    SharedLock lock(mutex_);
    for (const auto& entry : entries_) {
      if (tenant_extractor &&
          VERIFY_RESULT(tenant_extractor(entry.payload.AsSlice())) != options.tenant) {
        continue;
      }
      if (options.filter && !options.filter(entry.vector_id, entry.payload.AsSlice())) {
        continue;
      }
      auto distance = index_->Distance(query_vector, entry.vector);
      if (heap.size() < options.max_num_results) {
        heap.emplace(entry, distance);
      } else if (heap.top().GreaterThan(distance, entry.vector_id)) {
        heap.pop();
        heap.emplace(entry, distance);
      }
    }
    return Status::OK();
  }

 protected:
  Status DoInsert() {
    DCHECK(index_);
    for (const auto& entry : entries_) {
      if (registry_->IsCancelled()) {
        return STATUS(Aborted, "Vector insertion cancelled");
      }
      TEST_SYNC_POINT("VectorLSMInsertTask::DoInsert:Entry");
      RETURN_NOT_OK(index_->Insert(entry.vector_id, entry.vector, entry.payload.AsSlice()));
    }
    return Status::OK();
  }

  mutable rw_spinlock mutex_;
  std::shared_ptr<InsertRegistry> registry_;
  VectorIndexPtr index_;
  InsertCallback insert_callback_;
  std::vector<VectorIndexEntry<Vector>> entries_;
  uint64_t epoch_ = 0;
  WaitForFreeTasks waited_for_free_tasks_ = WaitForFreeTasks::kFalse;
  int64_t queued_bytes_ = 0;
  ScopedTrackedConsumption consumption_;
};

// Registry for all active Vector LSM insert subtasks.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSMInsertRegistryBase
    : public std::enable_shared_from_this<VectorLSMInsertRegistryBase<Vector, DistanceResult>> {
 public:
  using InsertTask = VectorLSMInsertTask<Vector, DistanceResult>;
  using InsertTaskList = boost::intrusive::list<InsertTask>;
  using InsertTaskPtr = std::unique_ptr<InsertTask>;
  using VectorIndexPtr = typename InsertTask::VectorIndexPtr;
  using InsertCallback = typename InsertTask::InsertCallback;

  virtual ~VectorLSMInsertRegistryBase() = default;

  void Shutdown() {
    for (;;) {
      {
        std::lock_guard lock(mutex_);
        auto expected = InsertRegistryState::kRunning;
        state_.compare_exchange_strong(
            expected, InsertRegistryState::kStopping, std::memory_order_acq_rel);
        TEST_SYNC_POINT("VectorLSMInsertRegistryBase::Shutdown:Stopping");
        if (allocated_tasks_ == 0) {
          break;
        }
      }
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, 1) << "Waiting for vector insertion tasks to finish";
      std::this_thread::sleep_for(100ms);
    }
  }

  void ExecuteTasks(InsertTaskList& list) EXCLUDES(mutex_) {
    DCHECK(!list.empty());
    auto last = --list.end();
    auto it = list.begin();
    {
      std::lock_guard lock(mutex_);
      // splice does not invalidate iterators, so `it` and `last` stay usable below.
      active_tasks_.splice(active_tasks_.end(), list);
    }
    // ++it reads the visited task's successor link without the mutex. This is safe up to `last`:
    // the link is only rewritten when the successor is unlinked, which cannot happen before the
    // successor is enqueued, i.e. after the read. The link of `last` could be rewritten by a
    // concurrent splice at any moment, so iteration stops at `last` and never reads it.
    while (it != last) {
      auto& task = *it++;
      thread_pool_.Enqueue(&task);
    }
    thread_pool_.Enqueue(&*last);
    TEST_SYNC_POINT("VectorLSMInsertRegistryBase::ExecuteTasks:Enqueued");
  }

  void TaskDone(InsertTask* raw_task) EXCLUDES(mutex_) {
    DCHECK_ONLY_NOTNULL(raw_task);

    InsertTaskPtr task(raw_task);
    {
      std::lock_guard lock(mutex_);
      --allocated_tasks_;
      // Catches a task that completed before ExecuteTasks moved it to active_tasks_.
      DCHECK(!active_tasks_.empty());
      active_tasks_.erase(active_tasks_.iterator_to(*raw_task));
      DoTaskDoneUnlocked(raw_task);
      ReturnTaskUnlocked(std::move(task));
    }
  }

  // Binds tasks allocated without index and callback. Must be called before ExecuteTasks.
  void BindTasks(
      InsertTaskList& tasks, const VectorIndexPtr& index, const InsertCallback& insert_callback) {
    for (auto& task : tasks) {
      // Make sure insert_callback is not moved but copied as it is used in several tasks.
      task.Bind(index, this->shared_from_this(), insert_callback);
    }
  }

  // Returns allocated tasks that will not be executed.
  void ReleaseTasks(InsertTaskList& tasks) EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    allocated_tasks_ -= tasks.size();
    while (!tasks.empty()) {
      InsertTaskPtr task(&tasks.front());
      tasks.pop_front();
      DoTaskDoneUnlocked(task.get());
      ReturnTaskUnlocked(std::move(task));
    }
  }

  bool HasRunningTasks() {
    SharedLock lock(mutex_);
    return !active_tasks_.empty();
  }

  // Stops allocations as Shutdown does, and makes running and queued tasks skip the vectors they
  // have not inserted yet. Shutdown still waits for the pool to dequeue the queued ones.
  void Cancel() EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    state_.store(InsertRegistryState::kCancelled, std::memory_order_release);
  }

  bool IsCancelled() const {
    return state_.load(std::memory_order_acquire) == InsertRegistryState::kCancelled;
  }

 protected:
  VectorLSMInsertRegistryBase(std::string log_prefix, rpc::ThreadPool& thread_pool)
      : log_prefix_(std::move(log_prefix)), thread_pool_(thread_pool) {}

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  // Allocated tasks must be bound with BindTasks before ExecuteTasks or returned with
  // ReleaseTasks.
  Result<InsertTaskList> DoAllocateTasks(size_t num_tasks) REQUIRES(mutex_) {
    if (state_.load(std::memory_order_acquire) != InsertRegistryState::kRunning) {
      return STATUS_FORMAT(ShutdownInProgress, "VectorLSM registry is shutting down");
    }
    InsertTaskList result;
    allocated_tasks_ += num_tasks;
    for (size_t left = num_tasks; left-- > 0;) {
      InsertTaskPtr task;
      if (task_pool_.empty()) {
        task = std::make_unique<InsertTask>();
      } else {
        task = std::move(task_pool_.back());
        task_pool_.pop_back();
      }
      result.push_back(*task.release());
    }
    return result;
  }

  Result<InsertTaskList> DoAllocateTasks(
      size_t num_tasks, const VectorIndexPtr& index,
      const InsertCallback& insert_callback) REQUIRES(mutex_) {
    auto result = VERIFY_RESULT(DoAllocateTasks(num_tasks));
    BindTasks(result, index, insert_callback);
    return result;
  }

  void ReturnTaskUnlocked(InsertTaskPtr&& task) REQUIRES(mutex_) {
    if (task_pool_.size() < FLAGS_vector_index_task_pool_size) {
      task_pool_.push_back(std::move(task));
    }
  }

  virtual void DoTaskDoneUnlocked([[maybe_unused]] InsertTask* task) REQUIRES(mutex_) {
    // Nothing to do, could be used in derived classes.
  }

  const std::string log_prefix_;
  rpc::ThreadPool& thread_pool_;
  std::shared_mutex mutex_;
  // Changed under mutex_, so no allocation passes the check after Shutdown found no tasks
  // allocated. Tasks read it without the lock.
  std::atomic<InsertRegistryState> state_{InsertRegistryState::kRunning};
  size_t allocated_tasks_ GUARDED_BY(mutex_) = 0;
  InsertTaskList active_tasks_ GUARDED_BY(mutex_);
  std::vector<InsertTaskPtr> task_pool_ GUARDED_BY(mutex_);
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSMInsertRegistry : public VectorLSMInsertRegistryBase<Vector, DistanceResult> {
 public:
  using Base = VectorLSMInsertRegistryBase<Vector, DistanceResult>;
  using InsertTask = typename Base::InsertTask;
  using InsertTaskList = typename Base::InsertTaskList;
  using SearchResults  = typename VectorLSM<Vector, DistanceResult>::SearchResults;

  VectorLSMInsertRegistry(const std::string& log_prefix, rpc::ThreadPool& thread_pool)
      : Base(Format("$0[I] ", log_prefix), thread_pool) {}

  // An insert that waits for free tasks waits while the tasks of other such inserts would reach
  // vector_index_max_insert_tasks. Inserts of applied writes run under the Raft lock of the
  // tablet, so they do not wait, and are not counted against that limit. The tablet leader
  // bounds them instead, see VectorLSM::InsertTasksSoftLimitReached.
  Result<InsertTaskList> AllocateTasks(size_t num_tasks, WaitForFreeTasks wait_for_free_tasks)
      EXCLUDES(mutex_) {
    UniqueLock lock(mutex_);
    while (wait_for_free_tasks && waiting_inserts_tasks_ &&
           waiting_inserts_tasks_ + num_tasks >= FLAGS_vector_index_max_insert_tasks) {
      // TODO(vector_index) Pass timeout here.
      if (allocated_tasks_cond_.wait_for(GetLockForCondition(lock), 1s) ==
              std::cv_status::timeout) {
        auto waiting_inserts_tasks = waiting_inserts_tasks_;
        lock.unlock();
        LOG_WITH_FUNC(WARNING)
            << "Long wait to allocate " << num_tasks << " tasks, allocated to waiting inserts: "
            << waiting_inserts_tasks << ", allowed: " << FLAGS_vector_index_max_insert_tasks;
        lock.lock();
      }
    }

    auto tasks = VERIFY_RESULT(DoAllocateTasks(num_tasks));
    for (auto& task : tasks) {
      // Stamp at allocate time so AdvanceEpochAndWait sees these tasks even if BindTasks is later.
      task.set_epoch(allocate_epoch_);
      task.set_waited_for_free_tasks(wait_for_free_tasks);
    }
    tasks_in_current_epoch_ += num_tasks;
    if (wait_for_free_tasks) {
      waiting_inserts_tasks_ += num_tasks;
    } else {
      write_tasks_.fetch_add(num_tasks, std::memory_order_relaxed);
    }
    return tasks;
  }

  // Tasks allocated by inserts that do not wait for free tasks. Reads without the lock, so the
  // result can be stale.
  size_t NumWriteTasks() const {
    return write_tasks_.load(std::memory_order_relaxed);
  }

  // Waits for tasks that were already allocated when this was called. Inserts that allocate after
  // the epoch is advanced are not waited for, so a continuous ingest cannot stall WaitForFlush.
  void AdvanceEpochAndWait() EXCLUDES(mutex_) {
    UniqueLock lock(mutex_);
    AdvanceEpochUnlocked();
    while (tasks_in_older_epochs_ != 0) {
      if (allocated_tasks_cond_.wait_for(GetLockForCondition(lock), 1s) ==
              std::cv_status::timeout) {
        LOG_WITH_PREFIX(WARNING)
            << "Long wait for existing vector insert tasks: " << tasks_in_older_epochs_
            << " older-epoch, " << tasks_in_current_epoch_ << " current-epoch, "
            << allocated_tasks_ << " allocated";
      }
    }
  }

  // Makes HasTasksInOlderEpochs cover the tasks allocated so far, without waiting for them.
  void AdvanceEpoch() EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    AdvanceEpochUnlocked();
  }

  bool HasTasksInOlderEpochs() EXCLUDES(mutex_) {
    SharedLock lock(mutex_);
    return tasks_in_older_epochs_ != 0;
  }

  void DoTaskDoneUnlocked(InsertTask* task) override REQUIRES(mutex_) {
    if (task->epoch() < allocate_epoch_) {
      DCHECK_GT(tasks_in_older_epochs_, 0);
      --tasks_in_older_epochs_;
    } else {
      DCHECK_GT(tasks_in_current_epoch_, 0);
      --tasks_in_current_epoch_;
    }
    if (task->waited_for_free_tasks()) {
      DCHECK_GT(waiting_inserts_tasks_, 0);
      --waiting_inserts_tasks_;
    } else {
      DCHECK_GT(write_tasks_.load(std::memory_order_relaxed), 0);
      write_tasks_.fetch_sub(1, std::memory_order_relaxed);
    }
    allocated_tasks_cond_.notify_all();
  }

  Result<SearchResults> Search(
      const Vector& query_vector, const SearchOptions& options,
      const VectorTenantExtractor& tenant_extractor) {
    typename InsertTask::SearchHeap heap;
    {
      SharedLock lock(mutex_);
      for (const auto& task : active_tasks_) {
        RETURN_NOT_OK(task.Search(heap, query_vector, options, tenant_extractor));
      }
    }
    return ReverseHeapToVector(heap);
  }

 private:
  using Base::LogPrefix;
  using Base::DoAllocateTasks;
  using Base::mutex_;
  using Base::active_tasks_;
  using Base::allocated_tasks_;

  std::condition_variable_any allocated_tasks_cond_;
  uint64_t allocate_epoch_ GUARDED_BY(mutex_) = 0;
  size_t tasks_in_current_epoch_ GUARDED_BY(mutex_) = 0;
  size_t tasks_in_older_epochs_ GUARDED_BY(mutex_) = 0;
  void AdvanceEpochUnlocked() REQUIRES(mutex_) {
    tasks_in_older_epochs_ += tasks_in_current_epoch_;
    tasks_in_current_epoch_ = 0;
    ++allocate_epoch_;
  }

  size_t waiting_inserts_tasks_ GUARDED_BY(mutex_) = 0;
  // Changed under mutex_. NumWriteTasks reads it without the lock.
  std::atomic<size_t> write_tasks_{0};
};

// Registry for all active Vector LSM insert subtasks.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSMMergeRegistry : public VectorLSMInsertRegistryBase<Vector, DistanceResult> {
 public:
  using Base = VectorLSMInsertRegistryBase<Vector, DistanceResult>;
  using InsertTaskList = typename Base::InsertTaskList;

  VectorLSMMergeRegistry(const std::string& log_prefix, rpc::ThreadPool& thread_pool)
      : Base(Format("$0[M] ", log_prefix), thread_pool) {}

  template <typename... Args>
  Result<InsertTaskList> AllocateTasks(size_t num_tasks, Args&&... args) EXCLUDES(mutex_) {
    // Sanity check for the case the flag has been set to 0 right before calling this method.
    size_t max_tasks = MaxCapacity();
    if (max_tasks == 0) {
      max_tasks = 1;
      LOG_WITH_PREFIX(INFO) << "Max merge tasks flag is 0, using 1 instead";
    }

    {
      UniqueLock lock(mutex_);
      if (allocated_tasks_ >= max_tasks) {
        return InsertTaskList{};
      }

      num_tasks = std::min(num_tasks, max_tasks - allocated_tasks_);
      return DoAllocateTasks(num_tasks, std::forward<Args>(args)...);
    }
  }

  size_t MaxCapacity() const {
    return FLAGS_vector_index_max_merge_tasks;
  }

 protected:
  using Base::LogPrefix;
  using Base::DoAllocateTasks;
  using Base::mutex_;
  using Base::allocated_tasks_;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
struct VectorLSM<Vector, DistanceResult>::MutableChunk {
  VectorIndexPtr index;

  // Must be accessed under VectorLSM::mutex_.
  size_t num_entries = 0;

  // See comments for kRunningMark.
  std::atomic<size_t> num_tasks = kRunningMark;

  // An access to this variable is synchronized by num_tasks: it is guaranteed that the variable
  // is set and it is safe to trigger save_callback only when num_tasks < kRunningMark.
  std::function<void()> save_callback;

  storage::UserFrontiersPtr applied_frontiers;

  // The frontiers of an insert, applied once its tasks finish.
  struct PendingFrontiers {
    storage::UserFrontiersPtr frontiers;
    size_t tasks_left;
  };
  using PendingFrontiersPtr = std::shared_ptr<PendingFrontiers>;

  // Inserts whose frontiers are not applied yet, in registration order. Frontiers are applied in
  // that order, each once, so a frontier update may depend on the order of the inserts.
  // Must be accessed under VectorLSM::mutex_.
  std::deque<PendingFrontiersPtr> pending_frontiers;

  // Frontiers of every registered insert, including the ones with running or failed tasks.
  // Reported as in-memory frontiers only, the immutable chunk gets applied_frontiers.
  storage::UserFrontiersPtr registered_frontiers;

  // Deletions take the capacity of the chunk, counted in vectors, by their memory: each
  // vector_bytes of it take the capacity of a vector. Must be accessed under VectorLSM::mutex_.
  size_t vector_bytes = 1;
  size_t num_deletions = 0;

  // See VectorLSMChunkHybridTimes::min_vector. The earliest deletion time, kMax without deletions.
  // Must be accessed under VectorLSM::mutex_.
  HybridTime min_vector_hybrid_time;
  HybridTime min_deletion_hybrid_time = HybridTime::kMax;

  void InitVectorBytes() {
    // The memory of a vector in the index, averaged over the vectors of a large enough budget.
    constexpr size_t kBytes = 1_MB;
    vector_bytes = std::max<size_t>(
        kBytes / std::max<size_t>(index->EstimateNumVectorsForBytes(kBytes), 1), 1);
  }

  size_t UsedCapacity(size_t extra_entries, size_t extra_deletions) const {
    const auto deletion_bytes =
        (num_deletions + extra_deletions) * VectorLSMDeletionMap::kAverageEntryBytes;
    return num_entries + extra_entries + ceil_div(deletion_bytes, vector_bytes);
  }

  // Must be triggered under VectorLSM::mutex_.
  bool HasNewData() const {
    return num_entries || num_deletions;
  }

  // Returns true if registration was successful. Otherwise, new mutable chunk should be allocated.
  // Invoked when owning VectorLSM holds the mutex.
  bool RegisterInsert(
      const std::vector<InsertEntry>& entries, const Options& options, size_t new_tasks,
      const VectorLSMInsertContext& context, HybridTime min_deletion_hybrid_time_of_insert,
      const PendingFrontiersPtr& insert_frontiers) {
    // An empty chunk is not always sized for the batch: empty inserts could have created it.
    if (!entries.empty() && num_entries + entries.size() > index->Capacity()) {
      return false;
    }
    // A chunk without data takes the deletions of any batch, so the new chunk does after a roll.
    if ((!entries.empty() || !context.deletions.empty()) && HasNewData() &&
        UsedCapacity(entries.size(), context.deletions.size()) > index->Capacity()) {
      return false;
    }
    num_entries += entries.size();
    num_deletions += context.deletions.size();
    num_tasks += new_tasks;
    if (!entries.empty()) {
      min_vector_hybrid_time.MakeAtMost(
          context.min_vector_hybrid_time.GetValueOr(HybridTime::kMin));
    }
    min_deletion_hybrid_time.MakeAtMost(min_deletion_hybrid_time_of_insert);
    if (!insert_frontiers) {
      return true;
    }
    // Published at registration, as a memtable publishes them on write, so the in-memory frontiers
    // cover the inserts with running tasks, e.g. for packing GC and IntentsDbFlushFilter.
    storage::UpdateFrontiers(registered_frontiers, *insert_frontiers->frontiers);
    // Applied once the tasks succeed, so a failed insert does not publish frontiers for unwritten
    // entries. An insert without entries has no tasks, its frontiers wait only for earlier inserts.
    // The chunk is saved only after every task finishes, so all of them are applied by then.
    pending_frontiers.push_back(insert_frontiers);
    ApplyReadyFrontiers();
    return true;
  }

  // Applies the frontiers of the inserts at the front of pending_frontiers whose tasks finished.
  void ApplyReadyFrontiers() {
    while (!pending_frontiers.empty() && pending_frontiers.front()->tasks_left == 0) {
      storage::UpdateFrontiers(applied_frontiers, *pending_frontiers.front()->frontiers);
      pending_frontiers.pop_front();
    }
  }

  void InsertTaskDone() {
    auto new_tasks = --num_tasks;
    if (new_tasks == 0) {
      DCHECK(save_callback);
      save_callback();
      save_callback = {};
    }
  }

  // Must be triggered under VectorLSM::mutex_.
  ImmutableChunkPtr Immutate(
      size_t order_no, VectorsNormalized vectors_normalized, std::promise<Status>* flush_promise) {
    // Move should not be used for index as the mutable chunk could still be used by other
    // entities, for example by VectorLSMInsertTask.
    // Clone so later successful Insert()s can still apply frontiers on this MutableChunk;
    // DoFlush replaces the immutable copy with the final ones before save.
    // No insert registers on this chunk any more, so registered_frontiers are moved.
    // The index also keeps the deletions, so a chunk without vectors hands it over too.
    return std::make_shared<ImmutableChunk>(
        order_no, vectors_normalized, HasNewData() ? index : VectorIndexPtr{},
        applied_frontiers ? applied_frontiers->Clone() : storage::UserFrontiersPtr{},
        std::move(registered_frontiers), flush_promise,
        VectorLSMChunkHybridTimes { .min_vector = min_vector_hybrid_time },
        min_deletion_hybrid_time);
  }

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(
        num_entries, num_tasks, applied_frontiers, registered_frontiers, num_deletions,
        min_vector_hybrid_time, min_deletion_hybrid_time);
  }
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
struct VectorLSM<Vector, DistanceResult>::ImmutableChunk {
  // Chunk's associated file metadata. Can be null.
  VectorLSMFileMetaDataPtr file;

  // Sort key in immutable_chunks_. Not required to be unique.
  // Flush assigns latest order_no + 1; compaction assigns per-output latest input order_no.
  const size_t order_no = 0;

  const VectorsNormalized vectors_normalized = VectorsNormalized::kFalse;

  // Must be accessed under LSM::mutex_ lock to guarantee thread-safety.
  ImmutableChunkState state = ImmutableChunkState::kInMemory;

  VectorIndexPtr index;

  // Must be accessed under LSM::mutex_ lock to guarantee thread-safety.
  storage::UserFrontiersPtr applied_frontiers;

  // See MutableChunk::registered_frontiers. Must be accessed under LSM::mutex_ lock.
  storage::UserFrontiersPtr registered_frontiers;

  const VectorLSMChunkHybridTimes hybrid_times;

  // See MutableChunk::min_deletion_hybrid_time. Used only until the chunk is saved.
  const HybridTime min_deletion_hybrid_time;

 private:
  // Must be accessed under LSM::mutex_ lock to guarantee thread-safety.
  std::promise<Status>* flush_promise = nullptr;

  std::atomic<CompactionState> compaction_state = { CompactionState::kNone };

 public:
  ImmutableChunk(
      size_t order_no_,
      VectorsNormalized vectors_normalized_,
      VectorLSMFileMetaDataPtr&& file_,
      VectorIndexPtr&& index_,
      storage::UserFrontiersPtr&& applied_frontiers_,
      ImmutableChunkState state_,
      const VectorLSMChunkHybridTimes& hybrid_times_)
      : file(std::move(file_)),
        order_no(order_no_),
        vectors_normalized(vectors_normalized_),
        state(state_),
        index(std::move(index_)),
        applied_frontiers(std::move(applied_frontiers_)),
        hybrid_times(hybrid_times_),
        min_deletion_hybrid_time(HybridTime::kMax)
  {}

  ImmutableChunk(
      size_t order_no_,
      VectorsNormalized vectors_normalized_,
      VectorIndexPtr&& index_,
      storage::UserFrontiersPtr&& applied_frontiers_,
      storage::UserFrontiersPtr&& registered_frontiers_,
      std::promise<Status>* flush_promise_,
      const VectorLSMChunkHybridTimes& hybrid_times_,
      HybridTime min_deletion_hybrid_time_)
      : order_no(order_no_),
        vectors_normalized(vectors_normalized_),
        state(ImmutableChunkState::kInMemory),
        index(std::move(index_)),
        applied_frontiers(std::move(applied_frontiers_)),
        registered_frontiers(std::move(registered_frontiers_)),
        hybrid_times(hybrid_times_),
        min_deletion_hybrid_time(min_deletion_hybrid_time_),
        flush_promise(flush_promise_)
  {}

  uint64_t serial_no() const {
    return file ? file->serial_no() : 0;
  }

  uint64_t file_size() const {
    return file ? file->total_size_on_disk() : 0;
  }

  // Must be triggered under LSM::mutex_ lock to guarantee thread-safety.
  bool IsOnDisk() const {
    return state == ImmutableChunkState::kOnDisk;
  }

  // Must be triggered under LSM::mutex_ lock to guarantee thread-safety.
  bool IsInManifest() const {
    return state == ImmutableChunkState::kInManifest;
  }

  // A chunk that only carries frontiers, e.g. one AdvanceFlushedFrontier adds.
  bool IsFrontiersOnly() const {
    return !file && !index;
  }

  // Must be triggered under LSM::mutex_ lock to guarantee thread-safety.
  void Flushed(const Status& status = Status::OK()) {
    if (flush_promise) {
      flush_promise->set_value(status);
      flush_promise = nullptr;
    }
  }

  void AddToUpdate(VectorLSMUpdatePB& update) {
    auto& added_chunk = *update.mutable_add_chunks()->Add();
    added_chunk.set_serial_no(serial_no());
    added_chunk.set_order_no(order_no);
    if (vectors_normalized) {
      added_chunk.set_vectors_normalized(true);
    }
    hybrid_times.ToPB(added_chunk);
    if (applied_frontiers) {
      applied_frontiers->Smallest().ToPB(added_chunk.mutable_smallest()->mutable_user_frontier());
      applied_frontiers->Largest().ToPB(added_chunk.mutable_largest()->mutable_user_frontier());
    }
  }

  // Hard links all files of this chunk into the specified directory.
  Status Link(Env& env, const Options& options, const std::string& dir) const {
    if (!file) {
      return Status::OK();
    }
    const auto serial_no = file->serial_no();
    const auto src_path = GetChunkPath(options, serial_no);
    const auto dst_path = GetChunkPath(dir, options.file_extension, serial_no);
    for (const auto& stored_file : DCHECK_NOTNULL(index.get())->StoredFiles(src_path)) {
      DCHECK(Slice(stored_file).starts_with(src_path));
      RETURN_NOT_OK(env.LinkFile(stored_file, dst_path + stored_file.substr(src_path.size())));
    }
    return Status::OK();
  }

  void MarkObsolete() {
    // Sanity check. The expectation is to obsolete only compacted chunks.
    // However, obsoleting of non-compacted chunks could become a valid case in future.
    CHECK_EQ(CompactionState::kCompacted, compaction_state.load(std::memory_order::acquire));
    if (file) {
      file->MarkObsolete();
    }
  }

  bool TryLockForCompaction() {
    auto expected_state = CompactionState::kNone;
    return compaction_state.compare_exchange_strong(expected_state, CompactionState::kCompacting);
  }

  bool UnlockForCompaction() {
    // A chunk can be "unlocked for compaction" if it is being compacted now or still non-compacted.
    auto expected_state = CompactionState::kCompacting;
    return compaction_state.compare_exchange_strong(expected_state, CompactionState::kNone) ||
           expected_state == CompactionState::kNone;
  }

  void Compacted() {
    // A chunk must fall into all stages before being marked as compacted:
    // kNone => kCompaction => kCompacted.
    auto expected_state = CompactionState::kCompacting;
    CHECK(compaction_state.compare_exchange_strong(expected_state, CompactionState::kCompacted));
    MarkObsolete();
  }

  // Must be triggered under LSM::mutex_ lock to guarantee thread-safety.
  bool ReadyForCompaction() const {
    return compaction_state.load(std::memory_order::acquire) == CompactionState::kNone &&
           IsInManifest();
  }

  std::string ToString() const {
    // TODO(vector_index): access to state and applied_frontiers should probably be under
    // LSM::mutex_.
    return YB_STRUCT_TO_STRING(
        order_no, state, file, applied_frontiers,
        (index, AsString(static_cast<void*>(index.get()))),
        hybrid_times, compaction_state);
  }

  std::string ToShortString() const {
    return Format(
        "{order_no: $0, serial_no: $1, file_size: $2}",
        order_no, serial_no(), file_size());
  }
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSM<Vector, DistanceResult>::CompactionScope {
 public:
  ~CompactionScope() {
    Unlock();
  }

  CompactionScope() = default;
  CompactionScope(const CompactionScope&) = delete;
  CompactionScope(CompactionScope&&) = default;

  CompactionScope& operator=(const CompactionScope&) = delete;
  CompactionScope& operator=(CompactionScope&&) = default;

  const ImmutableChunkPtrs& chunks() const {
    return chunks_;
  }

  bool HasChunkWithoutFile() const {
    return std::ranges::any_of(chunks_, [](const auto& chunk) { return !chunk->file; });
  }

  // Returns a stateful predicate matching the scope's chunks by identity.
  // The scope's chunks must form a sublist of the chunks fed to the predicate.
  // Wrap into std::ref for standard algorithms, they may copy predicates.
  auto MakeChunkMatcher() const {
    return [it = chunks_.begin(), end = chunks_.end()](const ImmutableChunkPtr& chunk) mutable {
      if (it != end && chunk == *it) {
        ++it;
        return true;
      }
      return false;
    };
  }

  bool empty() const {
    return chunks_.empty();
  }

  void reserve(size_t size) {
    chunks_.reserve(size);
  }

  size_t size() const {
    return chunks_.size();
  }

  // Must be triggered under LSM::mutex_ to have thread safe access to chunk's state.
  bool TryLock(const ImmutableChunkPtr& chunk) {
    DCHECK(chunk.get());
    if (!chunk->IsInManifest() || !chunk->TryLockForCompaction()) {
      return false;
    }

    chunks_.emplace_back(chunk);
    return true;
  }

  void Unlock() {
    for (auto& chunk : chunks_) {
      // Something went wrong: compacted chunks must be excluded from chunks_ collection.
      CHECK(chunk->UnlockForCompaction());
    }
  }

  void Compacted() {
    for (auto& chunk : chunks_) {
      chunk->Compacted();
    }
    // Required to unreference immutable chunks and their members.
    chunks_.clear();
  }

  void AddToUpdate(VectorLSMUpdatePB& update) {
    for (const auto& chunk : chunks_) {
      // A chunk without a file has no serial_no to remove it by, DoCompact writes a reset instead.
      if (chunk->file) {
        update.add_remove_chunks(chunk->file->serial_no());
      }
    }
  }

  std::string ToString() const {
    static auto chunks_formatter = [](const auto& chunk) {
      return chunk->ToShortString();
    };
    return YB_CLASS_TO_STRING((chunks, AsString(chunks_, chunks_formatter)));
  }

 private:
  // Continuous interval of chunks from LSM's immutable chunks collection.
  ImmutableChunkPtrs chunks_;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
struct VectorLSM<Vector, DistanceResult>::CompactionContext {
  size_t task_no;
  CompactionType type;
  // Reading an input chunk failed with Corruption, which happens before the manifest is acquired.
  bool damaged_input = false;

  ManifestUpdateType GetManifestUpdateType() const {
    return type == CompactionType::kManual ? ManifestUpdateType::kFull
                                           : ManifestUpdateType::kActual;
  }

  bool ForceManifestRoll() const {
    return type == CompactionType::kManual;
  }
};

// The deletions a compaction removes vectors by, and the hybrid times of its output chunks.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSM<Vector, DistanceResult>::CompactionDeletions {
 public:
  // Returns true when vector_id was deleted at or below the cutoff.
  Result<bool> IsDeleted(const VectorId& vector_id) {
    if (cutoff == HybridTime::kMin) {
      return false;
    }
    // Find returns kInvalid for a vector that was not deleted, which is above any cutoff.
    return VERIFY_RESULT(lookup.Find(vector_id)) <= cutoff;
  }

  HybridTime cutoff = HybridTime::kMin;

  // The saved deletions of all chunks.
  VectorLSMDeletionsLookup lookup;

  // The deletions of the input chunks the output keeps, sorted by vector id.
  VectorLSMDeletionList kept;

  // The hybrid times of the output chunks.
  VectorLSMChunkHybridTimes output_times;

  // See VectorLSMOptions::compaction_frontier, null when no read could miss a removed vector.
  storage::UserFrontierPtr output_frontier;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSM<Vector, DistanceResult>::CompactionTask : public PriorityThreadPoolTokenTask {
  using Base = PriorityThreadPoolTokenTask;
  using LSM = VectorLSM<Vector, DistanceResult>;

 public:
  CompactionTask(
      LSM& lsm,
      CompactionType compaction_type = CompactionType::kBackground,
      StdStatusCallback&& callback = {})
      : Base(lsm.options_.compaction_token->context()),
        lsm_(lsm),
        log_prefix_(Format("$0[TASK $1] ", lsm.LogPrefix(), SerialNo())),
        compaction_type_(compaction_type),
        callback_(std::move(callback)),
        priority_(CalculatePriority()) {
  }

  CompactionType compaction_type() const {
    return compaction_type_;
  }

  uint64_t group_no() const override {
    return kDefaultGroupNo;
  }

  int priority() const override {
    return priority_.load(std::memory_order::acquire);
  }

  void UpdatePriority() {
    priority_.store(CalculatePriority(), std::memory_order::release);
  }

  std::string ToString() const override {
    return yb::Format("{ serial_no: $0, compaction_type: $1 }", SerialNo(), compaction_type_);
  }

 private:
  void Run(const Status& ready, PriorityThreadPoolSuspender* suspender) override {
    TEST_SYNC_POINT("VectorLSM::CompactionTask::Run:Start");

    // Remember current serial_no to track possible changes in immutable chunks.
    const auto last_serial_no = lsm_.LastSerialNo();

    if (!ready.ok()) {
      LOG_WITH_PREFIX(INFO) << "Not ready: " << ready;
      return Completed(ready, last_serial_no);
    }

    auto status = DoRun(suspender);
    if (status.ok() || status.IsShutdownInProgress()) {
      LOG_WITH_PREFIX(INFO) << "Done: " << status;
    } else if (status.IsServiceUnavailable()) {
      // Not enough memory for the merged index. The input chunks stay as they are, and a later
      // compaction retries them.
      LOG_WITH_PREFIX(WARNING) << "Failed, to be retried: " << status;
    } else if (damaged_input_) {
      // A damaged input chunk, which would fail every later compaction too. The input chunks stay
      // as they are. The failed state would fail the next write, which crashes the tablet server,
      // so only background compactions stop, and searches that read the chunk return the error.
      LOG_WITH_PREFIX(WARNING) << "Failed, background compactions stopped: " << status;
      lsm_.auto_compactions_enabled_ = false;
    } else {
      LOG_WITH_PREFIX(ERROR) << "Failed: " << status;
      lsm_.CheckFailure(status);
    }
    Completed(status, last_serial_no);

    TEST_SYNC_POINT("VectorLSM::CompactionTask::Run:AfterCompleted");
  }

  bool ShouldRemoveWithKey(void* key) override {
    return key == &lsm_;
  }

  int CalculateGroupNoPriority(int active_tasks) const override {
    return PriorityThreadPool::kPriorityGroupBase - active_tasks;
  }

  int CalculatePriority() const {
    if (lsm_.IsShuttingDown()) {
      return PriorityThreadPool::kPriorityShuttingDown;
    }

    const int num_chunks  = narrow_cast<int>(lsm_.NumSavedImmutableChunks());
    const int start_bound = CompactionPriorityStartBound();
    int result = 0;
    if (num_chunks >= start_bound) {
      result = 1 + (num_chunks - start_bound) / CompactionPriorityStepSize();
    }
    return result;
  }

  Status DoRun(PriorityThreadPoolSuspender* suspender) {
    RETURN_NOT_OK(lsm_.GetFlushStatus());
    auto scope = lsm_.PickChunksForCompaction(compaction_type_);

    if (scope.empty()) {
      LOG_WITH_PREFIX(INFO) << "Nothing to compact";
      return Status::OK();
    }

    CompactionContext context {
      .task_no = SerialNo(),
      .type = compaction_type(),
    };

    auto status = lsm_.DoCompact(context, std::move(scope), suspender);
    damaged_input_ = context.damaged_input;
    return status;
  }

  void Completed(const Status& status, uint64_t last_serial_no) {
    if (callback_) {
      callback_(status);
    }
    // Out of memory is retried after the next flush, not right away, and a damaged chunk is not
    // retried. A chunked compaction changes the serial number by saving its first output chunks,
    // so it would be resubmitted at once and fail the same way.
    if (status.IsServiceUnavailable() || damaged_input_ ||
        last_serial_no == lsm_.LastSerialNo()) {
      lsm_.Deregister(*this);
    } else {
      lsm_.ScheduleBackgroundCompaction(this);
    }
  }

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  LSM& lsm_;
  std::string log_prefix_;
  CompactionType    compaction_type_;
  StdStatusCallback callback_;
  std::atomic<int>  priority_;
  bool damaged_input_ = false;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
VectorLSM<Vector, DistanceResult>::VectorLSM()
    // TODO(vector_index) Use correct env for encryption
    : env_(Env::Default()) {
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
VectorLSM<Vector, DistanceResult>::~VectorLSM() {
  StartShutdown();
  CompleteShutdown();

  // Clear an always-set field, so an in-flight compaction task that still dereferences this
  // VectorLSM observes the destruction via the check in LastSerialNo().
  options_.thread_pool = nullptr;

  TEST_SYNC_POINT("VectorLSM::~VectorLSM:Destroyed");
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::DoCheckRunning(
    const char* file_name, int line_number) const {
  if (!IsShuttingDown()) {
    return Status::OK();
  }

  Status status {
      Status::kShutdownInProgress, file_name, line_number, "VectorLSM is shutting down" };
  LOG_WITH_PREFIX(INFO) << status;
  return status;
}
#define RUNNING_STATUS() DoCheckRunning(__FILE__, __LINE__)

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::IsShuttingDown() const {
  return !shutdown_controller_.IsRunning();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::StartShutdown() {
  TEST_SYNC_POINT("VectorLSM::StartShutdown:Begin");

  auto scope = shutdown_controller_.StartShutdown();
  if (!scope) {
    LOG_IF_WITH_PREFIX(DFATAL, !scope.status().IsShutdownInProgress()) << scope.status();
    return;
  }

  LOG_WITH_PREFIX(INFO) << "VectorLSM shutdown started";
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::CompleteShutdown() {
  auto scope = shutdown_controller_.CompleteShutdown();
  if (!scope) {
    LOG_IF_WITH_PREFIX(DFATAL, !scope.status().IsShutdownInProgress()) << scope.status();
    return;
  }

  if (!insert_registry_) {
    return; // Was not opened.
  }
  insert_registry_->Shutdown();

  if (merge_registry_) {
    merge_registry_->Shutdown();
  }

  TEST_SYNC_POINT_CALLBACK(
      "VectorLSM::CompleteShutdown:RegistriesStopped",
      const_cast<std::string*>(&options_.storage_dir));

  // Wait for all chunks to be saved.
  auto start_time = CoarseMonoClock::now();
  auto last_warning_time = start_time;
  MonoDelta report_interval = 1s;
  for (;;) {
    size_t chunks_left;
    size_t saves_left;
    {
      std::lock_guard lock(mutex_);
      if (FlushesRetiredUnlocked()) {
        break;
      }
      chunks_left = updates_queue_.size();
      saves_left = pending_save_tasks_;
    }
    auto now = CoarseMonoClock::now();
    if (now > last_warning_time + report_interval) {
      LOG_WITH_PREFIX(WARNING) << "Long wait to save chunks: " << MonoDelta(now - start_time)
                               << ", chunks left: " << chunks_left
                               << ", saves left: " << saves_left;
      last_warning_time = now;
      report_interval = std::min<MonoDelta>(report_interval * 2, 30s);
    }
    std::this_thread::sleep_for(10ms);
  }

  // Remove not started compaction tasks from the thread pool.
  options_.compaction_token->Remove(this);

  TEST_SYNC_POINT("VectorLSM::CompleteShutdown:Waiting");

  // Prioritize remaining compaction tasks and wait for compactions to be completed.
  {
    // TODO(vector_index): probably options_.compaction_token->PrioritizeTask() should
    // be triggered here.
    UniqueLock lock(compaction_tasks_mutex_);
    for (auto* task : compaction_tasks_) {
      task->UpdatePriority();
    }
    // Wait not only for the registered tasks, but also for any in-flight manual compaction
    // registration to resolve. A manual compaction may set has_pending_manual_compaction_ and pass
    // the running check before shutdown started, then register its task after this point. Waiting
    // for the flag to clear guarantees such a registration either inserts a task (which is then
    // waited for here) or observes the shutdown and abandons it, so no task can be registered on a
    // VectorLSM that has already completed shutdown.
    WaitForCompactionTasksDone(lock, /* wait_for_no_pending_manual= */ true);
  }

  // Wait for obsolete files deletions if any.
  // TODO(vector_index): schedule obsolete files deletion on startup, see #27088.
  if (obsolete_files_remover_) {
    obsolete_files_remover_->Shutdown();
  }

  LOG_WITH_PREFIX(INFO) << "VectorLSM shutdown completed";
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
inline void VectorLSM<Vector, DistanceResult>::CheckFailure(const Status& status) {
  if (status.ok()) {
    return;
  }
  Status existing_status;
  {
    std::lock_guard lock(mutex_);
    if (failed_status_.ok()) {
      RecordFailureUnlocked(status);
      return;
    }
    existing_status = failed_status_;
  }
  YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 1)
      << "Vector LSM already in failed state: " << existing_status
      << ", while trying to set new failed state: " << status;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::RecordFailureUnlocked(const Status& status) {
  DCHECK(!status.ok());
  if (failed_status_.ok()) {
    failed_status_ = status;
  }
  // A later chunk may have retired its save task while waiting for an earlier manifest entry.
  ReleaseFlushWaitersUnlocked(failed_status_);
  writing_manifest_done_cv_.notify_all();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::ReleaseFlushWaitersUnlocked(const Status& status) {
  for (auto& [_, chunk] : updates_queue_) {
    chunk->Flushed(status);
  }
  updates_queue_empty_cv_.notify_all();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::Open(Options options) {
  std::lock_guard lock(mutex_);

  // A VectorLSM object is opened only once, see CreateDocVectorIndex().
  RSTATUS_DCHECK(!insert_registry_, IllegalState, "Vector LSM is already opened");
  SCHECK(
      (!options.normalized_vector_index_traits ||
       std::is_same_v<typename Vector::value_type, float>),
      InvalidArgument, "Only float vectors could be normalized");

  options_ = std::move(options);
  if (options_.metric_entity) {
    metrics_ = std::make_unique<vector_index::VectorLSMMetrics>(options_.metric_entity);
  }

  obsolete_files_remover_ = std::make_shared<VectorLSMFileRemover>(*env_, options_);

  insert_registry_ = std::make_shared<InsertRegistry>(
      options_.log_prefix, *options_.insert_thread_pool);
  merge_registry_ = std::make_shared<MergeRegistry>(
      options_.log_prefix, *options_.insert_thread_pool);

  // Manifest appends sync only the directory, not its entry in the parent. Losing that entry would
  // silently reopen the index empty.
  if (!env_->DirExists(options_.storage_dir)) {
    RETURN_NOT_OK(env_->CreateDirs(options_.storage_dir));
    RETURN_NOT_OK(env_->SyncDir(DirName(options_.storage_dir)));
  }
  auto load_result = VERIFY_RESULT(VectorLSMMetadataLoad(env_, options_.storage_dir));
  next_manifest_file_no_ = load_result.next_free_file_no;
  num_manifest_updates_ = load_result.num_updates;
  for (const auto& chunk_pb : load_result.chunks) {
    VectorLSMFileMetaDataPtr file;
    VectorIndexPtr index;
    if (chunk_pb.serial_no()) {
      const auto& traits =
          chunk_pb.vectors_normalized() && options_.normalized_vector_index_traits
              ? options_.normalized_vector_index_traits : options_.vector_index_traits;
      index = traits->Create(FactoryMode::kLoad, options_.store_vector_payload);

      const auto file_sizes = VERIFY_RESULT(GetChunkFileSize(chunk_pb.serial_no()));
      file = CreateVectorLSMFileMetaData(*index, chunk_pb.serial_no(), file_sizes);
    }

    auto user_frontiers = options_.frontiers_factory();
    RETURN_NOT_OK(user_frontiers->Smallest().FromPB(chunk_pb.smallest().user_frontier()));
    RETURN_NOT_OK(user_frontiers->Largest().FromPB(chunk_pb.largest().user_frontier()));
    auto hybrid_times = VectorLSMChunkHybridTimes::FromPB(chunk_pb);
    // A chunk without a file holds no vectors, also when its entry has no hybrid times, e.g. one
    // added by an older release or by VectorLSMMetadataModifyChunkFrontiers.
    if (!file) {
      hybrid_times.min_vector = HybridTime::kInvalid;
    }
    immutable_chunks_.push_back(std::make_shared<ImmutableChunk>(
        chunk_pb.order_no(), VectorsNormalized(chunk_pb.vectors_normalized()), std::move(file),
        std::move(index), std::move(user_frontiers), ImmutableChunkState::kInManifest,
        hybrid_times));

    last_serial_no_ = std::max<uint64_t>(last_serial_no_, chunk_pb.serial_no());
  }

  std::vector<std::promise<Status>> promises(immutable_chunks_.size());
  for (size_t i = 0; i != immutable_chunks_.size(); ++i) {
    auto& chunk = immutable_chunks_[i];
    if (!chunk->file) {
      promises[i].set_value(Status::OK());
      continue;
    }
    options_.insert_thread_pool->EnqueueFunctor([this, &promise = promises[i], &chunk] {
      auto status = chunk->index->LoadFromFile(
          GetChunkPath(options_, chunk->file->serial_no()),
          MaxConcurrentReads());
      if (!status.ok()) {
        status = status.CloneAndPrepend(Format("Failed to load $0", chunk->file->serial_no()));
        LOG_WITH_PREFIX(INFO) << status;
      }
      promise.set_value(status);
    });
  }
  // Fail rather than run with a vector index that fails every write, since applying a failed write
  // FATALs the tserver. On tablet open this fails only the tablet.
  Status load_status;
  for (auto& promise : promises) {
    auto status = promise.get_future().get();
    if (!status.ok() && load_status.ok()) {
      load_status = std::move(status);
    }
  }
  RETURN_NOT_OK(load_status);

  std::sort(
      immutable_chunks_.begin(), immutable_chunks_.end(), [](const auto& lhs, const auto& rhs) {
    return lhs->order_no < rhs->order_no;
  });
  immutable_chunks_ = CollapseFrontiersOnlyChunks(std::move(immutable_chunks_));
  LOG_WITH_PREFIX(INFO) << "Loaded " << immutable_chunks_.size() << " chunks, "
                        << "last serial no: " << last_serial_no_ << ", "
                        << "next manifest no: " << next_manifest_file_no_;
  VLOG_WITH_PREFIX(2)   << "Loaded " << AsString(immutable_chunks_);

  if (auto_compactions_enabled_) {
    LOG_WITH_PREFIX(INFO) << "Background compactions enabled";
  }

  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::StartDestroy() {
  StartShutdown();
  // Do not wait for a running backfill to insert the rest of its vectors, nor for chunks to be
  // saved just to be deleted, see IsDestroyed. Only a save already in progress is waited for.
  // Not the failed state: flushes that listed the index before its removal still read it.
  if (insert_registry_) {
    insert_registry_->Cancel();
  }
  if (merge_registry_) {
    merge_registry_->Cancel();
  }
  {
    std::lock_guard lock(mutex_);
    ReleaseFlushWaitersUnlocked(DestroyedStatus());
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::Destroy() {
  LOG_WITH_PREFIX(INFO) << __func__;
  StartDestroy();
  // Cancelled tasks still wait for the shared insert pool to dequeue them, so this can take as long
  // as the inserts queued before them, of every LSM of the tserver.
  CompleteShutdown();
  return env_->DeleteRecursively(options_.storage_dir);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::CreateCheckpoint(const std::string& out) {
  VLOG_WITH_PREFIX_AND_FUNC(1) << out;

  decltype(immutable_chunks_) chunks;
  {
    std::lock_guard lock(mutex_);
    chunks.reserve(immutable_chunks_.size());
    for (const auto& chunk : immutable_chunks_) {
      if (chunk->IsInManifest()) {
        chunks.push_back(chunk);
      }
    }
  }

  RETURN_NOT_OK(env_->CreateDirs(out));
  RETURN_NOT_OK(env_->SyncDir(DirName(out)));
  VectorLSMUpdatePB update;
  for (const auto& chunk : chunks) {
    RETURN_NOT_OK(chunk->Link(*env_, options_, out));
    chunk->AddToUpdate(update);
  }

  auto manifest_file = VERIFY_RESULT(VectorLSMMetadataOpenFile(env_, out, 0));
  RETURN_NOT_OK(VectorLSMMetadataAppendUpdate(*env_, *manifest_file, update));

  // Some chunks could become obsolete, let's explicitly unreference them. Their files are removed
  // by obsolete_files_remover_.
  chunks.clear();

  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::Insert(
    std::vector<InsertEntry> entries, const VectorLSMInsertContext& context) {
  // normalized_vector_index_traits is set only for a cosine index, and a cosine index must not get
  // zero vectors: the cosine distance to a zero vector is not defined, and the index would rank it
  // at distance 1, ahead of farther vectors. DocVectorIndex leaves them out before they get here,
  // see DocVectorIndex::IsEligibleVector.
  DCHECK(!options_.normalized_vector_index_traits ||
         FLAGS_TEST_vector_index_insert_ineligible_vectors ||
         std::ranges::none_of(entries, IsZeroVector<Vector>, &InsertEntry::vector));
  VLOG_WITH_PREFIX_AND_FUNC(5)
      << "entries: " << entries.size() << ", frontier: " << AsString(context.frontiers);

  if (NormalizesVectors()) {
    for (auto& entry : entries) {
      Normalize(entry.vector);
    }
  }

  size_t num_tasks = ceil_div<size_t>(entries.size(), FLAGS_vector_index_task_size);

  TEST_SYNC_POINT_CALLBACK(
      "VectorLSM::Insert:BeforeAllocateTasks", const_cast<std::string*>(&options_.storage_dir));

  // Allocate before registering on a chunk: a chunk counting tasks of a failed insert would never
  // save and hang CompleteShutdown, and its frontiers would claim vectors that were never inserted.
  typename InsertRegistry::InsertTaskList tasks;
  if (num_tasks) {
    tasks = VERIFY_RESULT(insert_registry_->AllocateTasks(
        num_tasks,
        WaitForFreeTasks(
            context.wait_for_free_tasks ||
            inserts_wait_for_free_tasks_.load(std::memory_order_acquire))));
    DCHECK_EQ(num_tasks, tasks.size());
  }
  auto release_tasks = CancelableScopeExit([this, &tasks] {
    insert_registry_->ReleaseTasks(tasks);
  });
  const auto min_deletion_hybrid_time = MinDeletionHybridTime(context.deletions);

  // Built before taking mutex_, which searches take.
  typename MutableChunk::PendingFrontiersPtr pending_frontiers;
  if (context.frontiers) {
    pending_frontiers = std::make_shared<typename MutableChunk::PendingFrontiers>(
        typename MutableChunk::PendingFrontiers {
          .frontiers = context.frontiers->Clone(),
          .tasks_left = num_tasks,
        });
  }
  MutableChunkPtr chunk;
  {
    std::lock_guard lock(mutex_);
    if (!failed_status_.ok()) {
      return failed_status_;
    }

    if (!mutable_chunk_) {
      RETURN_NOT_OK(CreateNewMutableChunk(entries.size(), context));
    }
    if (!mutable_chunk_->RegisterInsert(
            entries, options_, num_tasks, context, min_deletion_hybrid_time, pending_frontiers)) {
      RETURN_NOT_OK(RollChunk(entries.size(), context));
      RSTATUS_DCHECK(
          mutable_chunk_->RegisterInsert(
              entries, options_, num_tasks, context, min_deletion_hybrid_time, pending_frontiers),
          RuntimeError, "Failed to register insert into a new mutable chunk");
    }
    chunk = mutable_chunk_;
    if (num_tasks && context.chunk_holds) {
      // Counted as one more task, so the chunk is saved only after the hold is released.
      ++chunk->num_tasks;
    }
    if (!context.deletions.empty()) {
      // Same for the deletions, added below without holding mutex_.
      ++chunk->num_tasks;
    }
  }
  release_tasks.Cancel();

  if (!context.deletions.empty()) {
    TEST_SYNC_POINT("VectorLSM::Insert:BeforeInsertDeletions");
    chunk->index->InsertDeletions(context.deletions);
    ReleaseChunkHold(*chunk);
  }

  if (!num_tasks) {
    // An insert without entries only updates frontiers, or adds deletions.
    return Status::OK();
  }

  if (context.chunk_holds) {
    context.chunk_holds->emplace_back([this, chunk] {
      ReleaseChunkHold(*chunk);
    });
  }

  insert_registry_->BindTasks(
      tasks, chunk->index, [this, chunk, pending_frontiers](const Status& status) {
        // A chunk missing vectors must not be saved: other inserts into it that succeed can carry
        // later frontiers, so bootstrap would not replay the failed one. Crashing before the save
        // leaves it in the WAL. Skipping the save instead is not an option, an unsaved chunk would
        // block the updates queue and CompleteShutdown.
        // Only StartDestroy cancels insertion, and a destroyed LSM saves no chunks.
        if (!status.ok()) {
          LOG_IF_WITH_PREFIX(FATAL, !insert_registry_->IsCancelled())
              << "VectorLSM insertion failed: " << status;
        } else if (pending_frontiers) {
          std::lock_guard lock(mutex_);
          --pending_frontiers->tasks_left;
          chunk->ApplyReadyFrontiers();
        }
        chunk->InsertTaskDone();
      });

  size_t entries_per_task = ceil_div(entries.size(), num_tasks);
  auto tasks_it = tasks.begin();
  size_t index_in_task = 0;
  int64_t queued_bytes = 0;
  for (auto& entry : entries) {
    if (index_in_task == entries_per_task) {
      ++tasks_it;
      index_in_task = 0;
    }
    ++index_in_task;
    queued_bytes += tasks_it->Add(std::move(entry));
  }
  if (const auto& mem_tracker = options_.insert_queue_mem_tracker) {
    // Consumed once for the batch, each task releases its part.
    mem_tracker->Consume(queued_bytes);
    for (auto& task : tasks) {
      task.TakeQueuedMemory(mem_tracker);
    }
  }
  insert_registry_->ExecuteTasks(tasks);

  return Status::OK();
}

// Merges results from multiple chunks.
// results_with_chunk - already merged results from chunks on previous steps.
// chunk_results - results from a new chunk - chunk_index.
// max_num_results - limit for number of results.
// Expects that results_with_chunk and chunk_results already ordered by distance.
template<ValidDistanceResultType DistanceResult>
void MergeChunkResults(
    std::vector<VectorWithDistance<DistanceResult>>& combined_results,
    std::vector<VectorWithDistance<DistanceResult>>& chunk_results,
    size_t max_num_results) {
  // Store the current size of the existing results.
  auto old_size = std::min(combined_results.size(), max_num_results);

  // Because of concurrency we could get the same vector from different sources.
  // So remove duplicates from chunk_results before merging.
  {
    // It could happen that results were not sorted by vector id, when distances are equal.
    std::sort(chunk_results.begin(), chunk_results.end());
    auto it = combined_results.begin();
    auto end = combined_results.end();
    std::erase_if(chunk_results, [&it, end](const auto& entry) {
      while (it != end) {
        if (entry > *it) {
          ++it;
        } else if (entry.vector_id == it->vector_id) {
          return true;
        } else {
          break;
        }
      }
      return false;
    });
  }

  // Calculate the combined size of the existing and new chunk results.
  auto sum_size = old_size + chunk_results.size();

  // Resize the results vector to hold the merged results, but cap it at max_num_results.
  combined_results.resize(std::min(sum_size, max_num_results));

  // Initialize iterators for traversing both results:
  // lhi: left-hand iterator for the existing results, starting from the end.
  // rhi: right-hand iterator for the new chunk results, starting from the end.
  auto lhi = make_signed(old_size) - 1;
  auto rhi = make_signed(chunk_results.size()) - 1;

  // out_index: keeps track of where to insert the next result in the merged vector.
  auto out_index = sum_size;

  // Merge the results from both vectors while both have elements left.
  while (lhi >= 0 && rhi >= 0) {
    --out_index;

    // Compare elements from both sides, insert the larger one at the correct position.
    if (combined_results[lhi] <= chunk_results[rhi]) {
      if (out_index < combined_results.size()) {
        // Insert the new chunk result and associate it with the current chunk index.
        combined_results[out_index] = chunk_results[rhi];
      }
      --rhi;  // Move to the next element in the new chunk results.
    } else {
      if (out_index < combined_results.size()) {
        // Otherwise, move the element from the existing results.
        combined_results[out_index] = combined_results[lhi];
      }
      --lhi;  // Move to the next element in the existing results.
    }
  }

  // If any elements remain in the new chunk results, insert them.
  while (rhi >= 0) {
    --out_index;
    combined_results[out_index] = chunk_results[rhi];
    --rhi;
  }

  // At this point, the existing results don't need further processing
  // because they were already sorted in the correct position or ignored.
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::AllIndexes() const -> Result<std::vector<ChunkIndex>> {
  // TODO(vector_index) Optimize memory allocation.
  std::vector<ChunkIndex> result;
  {
    SharedLock lock(mutex_);
    RETURN_NOT_OK(failed_status_);

    result.reserve(1 + immutable_chunks_.size());
    if (mutable_chunk_) {
      result.push_back({ .index = mutable_chunk_->index });
    }
    for (const auto& chunk : immutable_chunks_) {
      if (chunk->index) {
        result.push_back(
            { .index = chunk->index, .hybrid_time_filter = chunk->hybrid_times.filter });
      }
    }
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::ManifestIndexes() const
    -> Result<std::vector<VectorIndexPtr>> {
  std::vector<VectorIndexPtr> result;
  SharedLock lock(mutex_);
  RETURN_NOT_OK(failed_status_);
  result.reserve(immutable_chunks_.size());
  for (const auto& chunk : immutable_chunks_) {
    // A chunk rolled but not yet in the manifest could still have inserts running.
    if (chunk->index && chunk->IsInManifest()) {
      result.push_back(chunk->index);
    }
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::Search(
    const Vector& query_vector, const SearchOptions& options) const ->
    Result<typename VectorLSM<Vector, DistanceResult>::SearchResults> {
  const auto& tenant_extractor = options_.vector_index_traits->tenant_extractor();
  // Otherwise the insert registry would match nothing, while the chunks reject the search.
  SCHECK(!tenant_extractor || !options.tenant.empty(), InvalidArgument,
         "Search of a vector index with tenants without a tenant");
  if (options.max_num_results == 0) {
    return SearchResults();
  }

  SCOPED_WAIT_STATUS(VectorIndex_Search);

  Vector query_vector_buffer;
  const auto& prepared_query_vector = PreparedVector(query_vector, query_vector_buffer);

  auto indexes = VERIFY_RESULT(AllIndexes());
  bool dump_stats = FLAGS_vector_index_dump_stats;

  auto start_registry_search = MonoTime::Now();
  auto intermediate_results = VERIFY_RESULT(insert_registry_->Search(
      prepared_query_vector, options, tenant_extractor));
  VLOG_WITH_PREFIX_AND_FUNC(4) << "Results from registry: " << AsString(intermediate_results);
  size_t num_results_from_insert_registry = intermediate_results.size();

  size_t sum_num_found_entries = 0;
  auto start_chunks_search = MonoTime::Now();
  for (const auto& [index, hybrid_time_filter] : indexes) {
    const SearchOptions* chunk_options = &options;
    SearchOptions filtered_chunk_options;
    Status filter_status;
    if (hybrid_time_filter && options_.write_time_extractor) {
      filtered_chunk_options = options;
      filtered_chunk_options.filter = ApplyHybridTimeFilter(
          std::cref(options_.write_time_extractor), hybrid_time_filter, std::cref(options.filter),
          &filter_status);
      chunk_options = &filtered_chunk_options;
    }
    auto chunk_results = VERIFY_RESULT(index->Search(prepared_query_vector, *chunk_options));
    RETURN_NOT_OK(filter_status);
    VLOG_WITH_PREFIX_AND_FUNC(4)
        << "Chunk " << index->IndexStatsStr() << " results: " << AsString(chunk_results);
    sum_num_found_entries += chunk_results.size();
    MergeChunkResults(intermediate_results, chunk_results, options.max_num_results);
  }
  auto stop_search = MonoTime::Now();
  auto search_insert_registry_time = start_chunks_search - start_registry_search;
  auto chunks_search_time = stop_search - start_chunks_search;

  if (metrics_) {
    metrics_->num_chunks->Increment(indexes.size());
    metrics_->total_found_entries->Increment(sum_num_found_entries);
    metrics_->insert_registry_entries->Increment(num_results_from_insert_registry);
    metrics_->insert_registry_search_us->Increment(search_insert_registry_time.ToMicroseconds());
    metrics_->chunks_search_us->Increment(chunks_search_time.ToMicroseconds());
  }

  LOG_IF_WITH_PREFIX_AND_FUNC(INFO, dump_stats)
      << "VI_STATS: Number of chunks: " << indexes.size() << ", entries found in all chunks: "
      << sum_num_found_entries << ", entries found in insert registry: "
      << num_results_from_insert_registry << ", time to search insert registry: "
      << search_insert_registry_time.ToPrettyString()
      << ", time to search index chunks: " << chunks_search_time.ToPrettyString();

  return intermediate_results;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
HybridTime VectorLSM<Vector, DistanceResult>::MinVectorHybridTime() const {
  auto result = HybridTime::kInvalid;
  SharedLock lock(mutex_);
  for (const auto& chunk : immutable_chunks_) {
    result.MakeAtMost(chunk->hybrid_times.min_vector);
  }
  if (mutable_chunk_) {
    result.MakeAtMost(mutable_chunk_->min_vector_hybrid_time);
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
VectorLSMDeletionsLookup VectorLSM<Vector, DistanceResult>::DeletionsLookup() const {
  std::vector<ChunkIndex> indexes;
  {
    SharedLock lock(mutex_);
    indexes.reserve(immutable_chunks_.size() + 1);
    for (const auto& chunk : immutable_chunks_) {
      if (chunk->index && chunk->index->NumDeletions()) {
        indexes.push_back(
            { .index = chunk->index, .hybrid_time_filter = chunk->hybrid_times.filter });
      }
    }
    if (mutable_chunk_ && mutable_chunk_->num_deletions) {
      indexes.push_back({ .index = mutable_chunk_->index });
    }
  }
  VectorLSMDeletionsLookup result;
  result.Reserve(indexes.size());
  for (auto& [index, hybrid_time_filter] : indexes) {
    result.Add(std::move(index), hybrid_time_filter);
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<size_t> VectorLSM<Vector, DistanceResult>::TotalEntries() const {
  while (insert_registry_->HasRunningTasks()) {
    std::this_thread::sleep_for(10ms);
  }
  auto indexes = VERIFY_RESULT(AllIndexes());
  size_t result = 0;
  for (const auto& chunk : indexes) {
    result += chunk.index->Size();
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
VectorLSMFileMetaDataPtr VectorLSM<Vector, DistanceResult>::CreateVectorLSMFileMetaData(
    VectorIndex& index, uint64_t serial_no, const VectorLSMChunkFileSizes& sizes) {
  auto* raw_ptr = new VectorLSMFileMetaData(serial_no, sizes);
  auto ptr = VectorLSMFileMetaDataPtr(
      raw_ptr, [remover = std::weak_ptr(obsolete_files_remover_)](VectorLSMFileMetaData* raw_ptr) {
    std::unique_ptr<VectorLSMFileMetaData> ptr { raw_ptr };
    if (!ptr->IsObsolete()) {
      return; // Non-obsolete files should be kept on disk, just release the memory.
    }

    // With the VectorLSM gone the file is left on disk.
    if (auto remover_ptr = remover.lock()) {
      remover_ptr->Add(std::move(ptr));
    }
    TEST_SYNC_POINT("VectorLSM::ObsoleteFileReleased");
  });

  index.Attach(ptr);
  return ptr;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
uint64_t VectorLSM<Vector, DistanceResult>::NextSerialNo() {
  std::lock_guard lock(mutex_);
  return ++last_serial_no_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
uint64_t VectorLSM<Vector, DistanceResult>::LastSerialNo() const {
  // thread_pool is always set on an opened VectorLSM and cleared in the destructor, so a null value
  // here means a compaction task is dereferencing the VectorLSM after it was destroyed.
  DCHECK_ONLY_NOTNULL(options_.thread_pool);

  SharedLock lock(mutex_);
  return last_serial_no_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::TEST_SkipManifestUpdateDuringShutdown() {
  LOG_WITH_PREFIX_AND_FUNC(INFO) << "Hit test condition";
  for (auto it = updates_queue_.begin(); it != updates_queue_.end();) {
    if (it->second->IsOnDisk()) {
      LOG_WITH_PREFIX_AND_FUNC(INFO) << "Erasing chunk: " << it->second->ToString();
      it = updates_queue_.erase(it);
    } else {
      ++it;
    }
  }
  if (updates_queue_.empty()) {
    updates_queue_empty_cv_.notify_all();
  }
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::ManifestAcquired() {
  SharedLock lock(mutex_);
  return writing_manifest_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::AcquireManifest() {
  UniqueLock lock(mutex_);
  TEST_SYNC_POINT_CALLBACK("VectorLSM::AcquireManifest:Waiting", this);
  // A failed writer may leave the manifest unusable. Waiters must retire without acquiring it.
  writing_manifest_done_cv_.wait(lock, [this]() NO_THREAD_SAFETY_ANALYSIS {
    return !writing_manifest_ || !failed_status_.ok();
  });
  if (!failed_status_.ok()) {
    return failed_status_;
  }
  writing_manifest_ = true;
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::ReleaseManifest() {
  std::lock_guard lock(mutex_);
  ReleaseManifestUnlocked();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::ReleaseManifestUnlocked() {
  writing_manifest_ = false;
  writing_manifest_done_cv_.notify_all();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<WritableFile*> VectorLSM<Vector, DistanceResult>::RollManifest() {
  manifest_file_ = VERIFY_RESULT(VectorLSMMetadataOpenFile(
      env_, options_.storage_dir, next_manifest_file_no_++));
  return manifest_file_.get();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::SaveIndexToFile(VectorIndex& index, uint64_t serial_no) ->
    Result<SaveIndexToFileResult> {
  VLOG_WITH_PREFIX(1) << Format(
      "Saving vector index on disk, serial_no: $0, num entries: $1, num deletions: $2",
      serial_no, index.Size(), index.NumDeletions());

  const auto file_path = GetChunkPath(options_, serial_no);
  auto new_index = VERIFY_RESULT(index.SaveToFile(file_path));
  auto& actual_index = new_index ? *new_index : index;

  const auto file_sizes = VERIFY_RESULT(GetChunkFileSize(serial_no));
  LOG_WITH_PREFIX(INFO) << Format(
      "Saved vector index on disk, serial_no: $0, num entries: $1, num deletions: $2, "
      "file size: $3, payload file size: $4, path: $5",
      serial_no, actual_index.Size(), actual_index.NumDeletions(), file_sizes.index_file,
      file_sizes.payload_file, file_path);

  return std::make_pair(
      CreateVectorLSMFileMetaData(actual_index, serial_no, file_sizes), new_index);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::DoSaveChunk(const ImmutableChunkPtr& chunk) {
  VLOG_WITH_PREFIX_AND_FUNC(3) << AsString(*chunk);

  Status injected;
  TEST_SYNC_POINT_CALLBACK("VectorLSM::DoSaveChunk:Status", &injected);
  RETURN_NOT_OK(injected);
  SaveIndexToFileResult saved;
  VectorIndexPtr index;
  {
    std::lock_guard lock(mutex_);
    if (chunk->index && chunk->index->Size() == 0 && chunk->index->NumDeletions() == 0) {
      // RegisterInsert can bump num_entries before any vector is written. Cancelled tasks leave
      // Size() == 0; SaveToFile rejects that and would pin the chunk in updates_queue_.
      chunk->index = {};
    }
    index = chunk->index;
  }
  if (index) {
    LOG_IF(DFATAL, chunk->file.get())
        << "Chunk is already saved to "
        << GetChunkPath(options_, chunk->file->serial_no());

    const auto serial_no = NextSerialNo();
    if (serial_no == 1 && FLAGS_TEST_vector_index_delay_saving_first_chunk_ms != 0) {
      std::this_thread::sleep_for(FLAGS_TEST_vector_index_delay_saving_first_chunk_ms * 1ms);
    }

    // Measures the time to serialize and write a single vector index chunk file to disk.
    const auto flush_start = MonoTime::Now();
    saved = VERIFY_RESULT(SaveIndexToFile(*index, serial_no));
    if (metrics_) {
      metrics_->flush_write_bytes->IncrementBy(saved.first->total_size_on_disk());
      metrics_->flush_us->Increment((MonoTime::Now() - flush_start).ToMicroseconds());
    }
    if (TEST_sleep_after_saving_chunk) {
      SleepFor(TEST_sleep_after_saving_chunk);
    }
  }

  // Before the chunk is marked on disk, so the wait does not hold the manifest.
  if (options_.wait_frontier_durable && chunk->applied_frontiers) {
    options_.wait_frontier_durable(chunk->applied_frontiers->Largest());
  }

  TEST_SYNC_POINT("VectorLSM::DoSaveChunk:BeforeManifestCheck");

  WritableFile* manifest_file = nullptr;
  ImmutableChunkPtr writing_chunk;
  const bool stopping = IsShuttingDown();
  {
    std::lock_guard lock(mutex_);
    chunk->file = std::move(saved.first);
    if (saved.second) {
      VLOG_WITH_PREFIX_AND_FUNC(3)
          << "Update index: " << AsString(*chunk) << " => "
          << AsString(saved.second->IndexStatsStr());
      chunk->index = std::move(saved.second);
    }
    chunk->state = ImmutableChunkState::kOnDisk;
    if (stopping && FLAGS_TEST_vector_index_skip_manifest_update_during_shutdown) {
      return TEST_SkipManifestUpdateDuringShutdown();
    }

    if (writing_manifest_) {
      TEST_SYNC_POINT("VectorLSM::DoSaveChunk:ManifestWriteSkipped");
      return Status::OK();
    }

    auto it = updates_queue_.find(chunk->order_no);
    RSTATUS_DCHECK(
        it != updates_queue_.end(), RuntimeError,
        "Missing chunk in updates queue: $0", chunk->order_no);

    // It is required to preserve the order of chunks on disk. For that purpose we are iterating
    // back in the ordered flushing queue to make sure all the chunks, starting from the given
    // to the very first chunk, are on disk. The subsequent UpdateManifest() not necessary stop on
    // the given chunk, it takes all the on-disk chunks into account starting from the first one.
    // TODO(vector_index): probably the cycle could be replaced with `updates_queue_.begin() == it`
    // or `updates_queue_.begin()->second->IsOnDisk()`.
    // to identify if we need to capture writing_manifest_.
    VLOG_WITH_PREFIX_AND_FUNC(4) << "Updates queue: " << AsString(updates_queue_);
    for (;;) {
      if (!it->second->IsOnDisk()) {
        return Status::OK();
      }
      if (it == updates_queue_.begin()) {
        break;
      }
      --it;
    }
    writing_manifest_ = true;
    manifest_file = manifest_file_ ? manifest_file_.get() : VERIFY_RESULT(RollManifest());
    writing_chunk = updates_queue_.begin()->second;
  }

  return UpdateManifest(*manifest_file, std::move(writing_chunk), /* schedule_compaction = */ true);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::AddChunkToManifest(
    WritableFile& manifest_file, ImmutableChunk& chunk) {
  DCHECK_EQ(chunk.state, ImmutableChunkState::kOnDisk);
  DCHECK(ManifestAcquired());

  VectorLSMUpdatePB update;
  chunk.AddToUpdate(update);
  VLOG_WITH_PREFIX_AND_FUNC(3) << update.ShortDebugString();

  Status injected;
  TEST_SYNC_POINT_CALLBACK("VectorLSM::AddChunkToManifest:Status", &injected);
  RETURN_NOT_OK(injected);
  RETURN_NOT_OK(VectorLSMMetadataAppendUpdate(*env_, manifest_file, update));

  // TODO(vector_index): print chunk number as well, could be covered within #27098.
  LOG_WITH_PREFIX(INFO) << Format("Added chunk to manifest: $0", chunk.ToShortString());
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::UpdateManifest(
    WritableFile& manifest_file, ImmutableChunkPtr chunk, bool schedule_compaction) {
  auto status = AddOnDiskChunksToManifest(manifest_file, std::move(chunk));
  if (!status.ok()) {
    // Manifest stays acquired on failure, so queued chunks would never flush.
    std::lock_guard lock(mutex_);
    RecordFailureUnlocked(status);
    return status;
  }

  if (schedule_compaction) {
    TEST_SYNC_POINT("VectorLSM::UpdateManifest:BeforeScheduleCompaction");
    // Scheduled once after the loop so the compaction could pick all flushed chunks.
    ScheduleBackgroundCompaction(/* finished_task= */ nullptr);
  }

  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::AddOnDiskChunksToManifest(
    WritableFile& manifest_file, ImmutableChunkPtr chunk) {
  auto* file = &manifest_file;
  for (; chunk; chunk = NextChunkToManifest()) {
    RETURN_NOT_OK(AddChunkToManifest(*file, *chunk));
    if (MarkChunkInManifest(chunk)) {
      // A rewrite replaces the manifest file.
      file = VERIFY_RESULT(RewriteManifest());
    }
  }
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::MarkChunkInManifest(const ImmutableChunkPtr& chunk) {
  std::lock_guard lock(mutex_);
  ++num_manifest_updates_;
  chunk->state = ImmutableChunkState::kInManifest;
  chunk->Flushed(); // TODO(vector_index): maybe trigger outside the lock.

  auto num_erased = updates_queue_.erase(chunk->order_no);
  CHECK_EQ(num_erased, 1) << "Failed to remove written chunk from updates queue";
  if (updates_queue_.empty()) {
    updates_queue_empty_cv_.notify_all();
  }
  MergeFrontiersOnlyChunks(chunk);

  const auto max_updates = FLAGS_vector_index_max_manifest_updates;
  return max_updates && num_manifest_updates_ >= max_updates;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::NextChunkToManifest() -> ImmutableChunkPtr {
  std::lock_guard lock(mutex_);
  auto chunk = OnDiskChunkToManifest();
  if (!chunk) {
    ReleaseManifestUnlocked();
  }
  return chunk;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::OnDiskChunkToManifest() const -> ImmutableChunkPtr {
  if (updates_queue_.empty() || !updates_queue_.begin()->second->IsOnDisk()) {
    return nullptr;
  }
  return updates_queue_.begin()->second;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::MergeFrontiersOnlyChunks(const ImmutableChunkPtr& chunk) {
  auto mergeable = [](const ImmutableChunk& c) {
    return c.IsFrontiersOnly() && c.ReadyForCompaction();
  };
  if (!mergeable(*chunk)) {
    return;
  }
  auto it = std::ranges::find(immutable_chunks_, chunk);
  if (it == immutable_chunks_.begin() || it == immutable_chunks_.end()) {
    return;
  }
  auto& previous = *std::prev(it);
  if (!mergeable(*previous)) {
    return;
  }
  // Only a compaction removes a frontiers only chunk, and an index without vectors does not
  // compact, so merge them into one. A new chunk, so a checkpoint that took the two still writes
  // their own frontiers. The older frontiers are applied first.
  auto frontiers = previous->applied_frontiers ? previous->applied_frontiers->Clone()
                                               : storage::UserFrontiersPtr{};
  if (chunk->applied_frontiers) {
    storage::UpdateFrontiers(frontiers, *chunk->applied_frontiers);
  }
  previous = std::make_shared<ImmutableChunk>(
      chunk->order_no, chunk->vectors_normalized, VectorLSMFileMetaDataPtr{}, VectorIndexPtr{},
      std::move(frontiers), ImmutableChunkState::kInManifest, chunk->hybrid_times);
  immutable_chunks_.erase(it);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<WritableFile*> VectorLSM<Vector, DistanceResult>::RewriteManifest() {
  DCHECK(ManifestAcquired());
  // Searches take mutex_, so open the new file before taking it and close the old one after.
  // Only the manifest holder rolls the manifest.
  const auto file_no = next_manifest_file_no_++;
  auto file = VERIFY_RESULT(VectorLSMMetadataOpenFile(env_, options_.storage_dir, file_no));
  auto* manifest_file = file.get();
  VectorLSMUpdatePB update;
  size_t num_updates;
  {
    std::lock_guard lock(mutex_);
    AddManifestChunksToReset(immutable_chunks_, [](const auto&) { return false; }, update);
    manifest_file_.swap(file);
    num_updates = std::exchange(num_manifest_updates_, 1);
  }
  file.reset();
  RETURN_NOT_OK(VectorLSMMetadataAppendUpdate(*env_, *manifest_file, update));
  WARN_NOT_OK(
      VectorLSMMetadataDeleteFilesBefore(env_, options_.storage_dir, file_no),
      LogPrefix() + "Delete outdated manifest files");
  LOG_WITH_PREFIX(INFO)
      << "Rewrote manifest of " << num_updates << " updates with "
      << update.add_chunks_size() << " chunks";
  return manifest_file;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::SaveChunk(const ImmutableChunkPtr& chunk) {
  auto retire = ScopeExit([this] {
    TEST_SYNC_POINT_CALLBACK("VectorLSM::SaveChunk:BeforeRetirement", this);
    std::lock_guard lock(mutex_);
    // Every path that schedules SaveChunk must have counted it; an underflow here would make
    // FlushesRetiredUnlocked never true and hang flush waits and shutdown.
    DCHECK_GT(pending_save_tasks_, 0);
    --pending_save_tasks_;
    updates_queue_empty_cv_.notify_all();
  });
  if (TEST_sleep_during_flush && chunk->order_no) {
    SleepFor(TEST_sleep_during_flush);
  }

  if (IsDestroyed()) {
    // Also covers a chunk that a flush queued after StartDestroy released the queued ones.
    std::lock_guard lock(mutex_);
    chunk->Flushed(DestroyedStatus());
    return;
  }

  Status status;
  {
    std::lock_guard lock(mutex_);
    status = failed_status_;
  }
  if (status.ok()) {
    status = DoSaveChunk(chunk);
  }
  if (!status.ok()) {
    CheckFailure(status);
    LOG_WITH_PREFIX(ERROR) << "Save chunk failed: " << status;
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::DoFlush(std::promise<Status>* promise) {
  size_t order_no = immutable_chunks_.empty() ? 0 : immutable_chunks_.back()->order_no + 1;
  immutable_chunks_.push_back(
      mutable_chunk_->Immutate(order_no, NormalizesVectors(), promise));
  auto chunk = immutable_chunks_.back();
  updates_queue_.emplace(chunk->order_no, chunk);

  mutable_chunk_->save_callback = [this, chunk, mut = mutable_chunk_]() {
    {
      std::lock_guard lock(mutex_);
      // Replaced, not merged: a frontier update may remove what the copy still holds.
      chunk->applied_frontiers =
          mut->applied_frontiers ? mut->applied_frontiers->Clone() : storage::UserFrontiersPtr{};
    }
    SaveChunk(chunk);
    // The chunk is already in the manifest and Flush(wait = true) may have returned, but this
    // task still holds the chunk.
    TEST_SYNC_POINT("VectorLSM::DoFlush:AfterSaveChunk");
  };

  auto tasks = mutable_chunk_->num_tasks -= kRunningMark;
  RSTATUS_DCHECK_LT(tasks, kRunningMark, RuntimeError, "Wrong value for num_tasks");
  ++pending_save_tasks_;
  if (tasks == 0) {
    const bool queued = options_.insert_thread_pool->EnqueueFunctor(mutable_chunk_->save_callback);
    mutable_chunk_->save_callback = {};
    if (!queued) {
      --pending_save_tasks_;
      RecordFailureUnlocked(
          STATUS(ShutdownInProgress, "Vector flush executor is shutting down"));
      return failed_status_;
    }
  }
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::ReleaseChunkHold(MutableChunk& chunk) {
  if (--chunk.num_tasks == 0) {
    // Holds are released on the write path, so save the chunk on the insert thread pool.
    DCHECK(chunk.save_callback);
    const bool queued = options_.insert_thread_pool->EnqueueFunctor(chunk.save_callback);
    chunk.save_callback = {};
    if (!queued) {
      // DoFlush counted this save task; retire it here or shutdown waits for it forever.
      std::lock_guard lock(mutex_);
      --pending_save_tasks_;
      RecordFailureUnlocked(
          STATUS(ShutdownInProgress, "Vector flush executor is shutting down"));
    }
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::RollChunk(
    size_t num_entries, const VectorLSMInsertContext& context) {
  VLOG_WITH_PREFIX_AND_FUNC(2)
      << "num_entries: " << num_entries << ", chunk_size: " << context.chunk_size;
  RETURN_NOT_OK(DoFlush(/* promise=*/ nullptr));
  return CreateNewMutableChunk(num_entries, context);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::GetChunkFileSize(
    uint64_t serial_no) const -> Result<VectorLSMChunkFileSizes> {
  auto chunk_path = GetChunkPath(options_, serial_no);
  VectorLSMChunkFileSizes result;
  result.index_file = VERIFY_RESULT(env_->GetFileSize(chunk_path));
  if (options_.vector_index_traits->StoresPayloadInSeparateFile()) {
    // The payload file is missing when the chunk has no attached payloads.
    // TODO(vector_index): a lost payload file looks the same as a chunk without attached
    // payloads. Record whether the chunk has a payload file in the manifest to tell them apart
    // on open.
    auto payload_path = VectorIndexPayloadFilePath(chunk_path);
    if (env_->FileExists(payload_path)) {
      result.payload_file = VERIFY_RESULT(env_->GetFileSize(payload_path));
    }
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::EstimateNumVectorsForBytes(size_t bytes_limit) const {
  if (bytes_limit == 0) {
    return 0;
  }
  return NewChunkTraits()->EstimateNumVectorsForBytes(bytes_limit);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::DefaultChunkCapacity() const {
  const size_t max_vectors = FLAGS_vector_index_initial_chunk_size;
  const size_t max_vectors_for_memory =
      EstimateNumVectorsForBytes(FLAGS_vector_index_initial_chunk_memstore_size_mb * 1_MB);
  return max_vectors && max_vectors_for_memory
      ? std::min(max_vectors, max_vectors_for_memory)
      : std::max(max_vectors, max_vectors_for_memory);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<typename VectorLSM<Vector, DistanceResult>::VectorIndexPtr>
VectorLSM<Vector, DistanceResult>::CreateVectorIndex(
    size_t capacity, rocksdb::Cache::ReservationMode reservation_mode) const {
  VLOG_WITH_PREFIX_AND_FUNC(1) << "requested capacity: " << capacity;

  auto index = NewChunkTraits()->Create(FactoryMode::kCreate, options_.store_vector_payload);
  RETURN_NOT_OK(index->Reserve(
      capacity, options_.insert_thread_pool->options().max_workers, MaxConcurrentReads(),
      reservation_mode));

  VLOG_WITH_PREFIX_AND_FUNC(1) << "created index with capacity: " << index->Capacity();
  return index;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::CreateNewMutableChunk(
    size_t num_entries, const VectorLSMInsertContext& context) {
  const auto capacity = std::max(
      num_entries, context.chunk_size ? context.chunk_size : DefaultChunkCapacity());
  VLOG_WITH_PREFIX_AND_FUNC(1)
      << "num_entries: " << num_entries << ", chunk_size: " << context.chunk_size
      << ", capacity: " << capacity;
  VectorIndexPtr index;
  // Only an empty chunk's index can be reused: DoFlush hands a chunk's index over to the
  // immutable chunk being saved when the chunk has entries or deletions (see
  // MutableChunk::Immutate).
  if (mutable_chunk_ && !mutable_chunk_->HasNewData() &&
      mutable_chunk_->index->Capacity() >= capacity) {
    // Not reachable with the current code.
    VLOG_WITH_PREFIX_AND_FUNC(2) << "reusing index of " << AsString(*mutable_chunk_);
    index = std::move(mutable_chunk_->index);
  } else {
    index = VERIFY_RESULT(CreateVectorIndex(capacity, context.reservation_mode));
  }

  mutable_chunk_ = std::make_shared<MutableChunk>();
  mutable_chunk_->index = std::move(index);
  mutable_chunk_->InitVectorBytes();
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::Flush(bool wait) {
  LOG_WITH_PREFIX_AND_FUNC(INFO) << "wait: " << wait;

  if (TEST_sleep_during_flush) {
    SleepFor(TEST_sleep_during_flush);
  }

  RETURN_NOT_OK(RUNNING_STATUS());

  Status injected;
  TEST_SYNC_POINT_CALLBACK("VectorLSM::Flush:Status", &injected);
  RETURN_NOT_OK(injected);

  std::promise<Status> promise;
  {
    std::lock_guard lock(mutex_);
    if (!failed_status_.ok()) {
      return failed_status_;
    }
    if (!mutable_chunk_) {
      LOG_WITH_PREFIX_AND_FUNC(INFO) << "Noting to flush";
      return Status::OK();
    }
    VLOG_WITH_PREFIX_AND_FUNC(1) << mutable_chunk_->num_entries << " entries";
    RETURN_NOT_OK(DoFlush(wait ? &promise : nullptr));
    mutable_chunk_ = nullptr;
  }
  // After this point a concurrent Insert() allocates a new mutable chunk. CreateSplitChildTablet
  // calls Flush(wait=false) then WaitForFlush(); the latter must still see those inserts.
  TEST_SYNC_POINT("VectorLSM::Flush:AfterDoFlush");

  return wait ? promise.get_future().get() : Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::ModifyChunkFrontiers(const FrontiersModifier& modify) {
  RETURN_NOT_OK(RUNNING_STATUS());

  RETURN_NOT_OK(AcquireManifest());
  auto release_manifest = ScopeExit([this] { ReleaseManifest(); });

  std::vector<std::pair<ImmutableChunkPtr, storage::UserFrontiersPtr>> modified;
  VectorLSMUpdatePB update;
  update.set_reset(true);
  WritableFile* manifest_file = nullptr;
  {
    std::lock_guard lock(mutex_);
    // Not RETURN_NOT_OK: it would move the failure out of the member, see AdvanceFlushedFrontier.
    if (!failed_status_.ok()) {
      return failed_status_;
    }
    // A frontiers only mutable chunk counts too: modify would not reach it.
    SCHECK(!MutableChunkHasNewData(storage::IncludeMemTableWithoutEntries::kTrue), IllegalState,
           "Cannot modify chunk frontiers of a vector index with unflushed entries or frontiers");
    for (const auto& chunk : immutable_chunks_) {
      SCHECK(chunk->IsInManifest(), IllegalState,
             "Cannot modify chunk frontiers of a vector index with unflushed chunks");
    }
    if (immutable_chunks_.empty()) {
      return Status::OK();
    }

    // Modify copies, so the in-memory chunks keep matching the manifest if the write fails.
    modified.reserve(immutable_chunks_.size());
    for (const auto& chunk : immutable_chunks_) {
      auto frontiers = chunk->applied_frontiers ? chunk->applied_frontiers->Clone()
                                             : storage::UserFrontiersPtr{};
      if (frontiers) {
        modify(*frontiers);
      }
      chunk->AddToUpdate(update);
      if (frontiers) {
        auto& added_chunk = *update.mutable_add_chunks(update.add_chunks_size() - 1);
        frontiers->Smallest().ToPB(added_chunk.mutable_smallest()->mutable_user_frontier());
        frontiers->Largest().ToPB(added_chunk.mutable_largest()->mutable_user_frontier());
      }
      modified.emplace_back(chunk, std::move(frontiers));
    }
    manifest_file = VERIFY_RESULT(RollManifest());
  }

  VLOG_WITH_PREFIX_AND_FUNC(3) << update.ShortDebugString();
  RETURN_NOT_OK(VectorLSMMetadataAppendUpdate(*env_, *manifest_file, update));

  {
    std::lock_guard lock(mutex_);
    num_manifest_updates_ = 1;
    for (auto& [chunk, frontiers] : modified) {
      chunk->applied_frontiers = std::move(frontiers);
    }
  }
  LOG_WITH_PREFIX(INFO) << "Modified frontiers of " << modified.size() << " chunks";
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<bool> VectorLSM<Vector, DistanceResult>::AdvanceFlushedFrontier(
    const storage::UserFrontiers& frontiers) {
  RETURN_NOT_OK(RUNNING_STATUS());

  ImmutableChunkPtr chunk;
  {
    std::lock_guard lock(mutex_);
    // RETURN_NOT_OK on a non-const lvalue moves from it. That would clear failed_status_, and a
    // chunk whose save failed would then keep WaitForFlush and CompleteShutdown waiting forever.
    if (!failed_status_.ok()) {
      return failed_status_;
    }
    // A frontiers only mutable chunk counts too: the flushed frontier must not pass it.
    if (MutableChunkHasNewData(storage::IncludeMemTableWithoutEntries::kTrue)) {
      return false;
    }
    for (const auto& immutable_chunk : immutable_chunks_) {
      if (!immutable_chunk->IsInManifest()) {
        return false;
      }
    }

    auto user_frontiers = frontiers.Clone();
    const size_t order_no =
        immutable_chunks_.empty() ? 0 : immutable_chunks_.back()->order_no + 1;
    // Once in the manifest, the chunk is merged with a previous frontiers only chunk, see
    // MergeFrontiersOnlyChunks.
    chunk = std::make_shared<ImmutableChunk>(
        order_no, NormalizesVectors(), VectorIndexPtr{}, std::move(user_frontiers),
        /* registered_frontiers= */ storage::UserFrontiersPtr{}, /* flush_promise= */ nullptr,
        VectorLSMChunkHybridTimes {}, /* min_deletion_hybrid_time= */ HybridTime::kMax);
    immutable_chunks_.push_back(chunk);
    updates_queue_.emplace(order_no, chunk);
    // SaveChunk retires one counted task; this is the third producer besides DoFlush and
    // ReleaseChunkHold.
    ++pending_save_tasks_;
  }

  const bool queued =
      options_.insert_thread_pool->EnqueueFunctor([this, chunk] { SaveChunk(chunk); });
  if (!queued) {
    std::lock_guard lock(mutex_);
    --pending_save_tasks_;
    RecordFailureUnlocked(STATUS(ShutdownInProgress, "Vector flush executor is shutting down"));
    return failed_status_;
  }
  return true;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
storage::FrontierInfo VectorLSM<Vector, DistanceResult>::GetFrontiers(
    storage::FrontierKinds kinds) {
  const bool need_flushed = kinds.Test(storage::FrontierKind::kFlushed);
  const bool need_in_memory_smallest = kinds.Test(storage::FrontierKind::kInMemorySmallest);
  const bool need_in_memory_largest = kinds.Test(storage::FrontierKind::kInMemoryLargest);
  const bool need_in_memory = need_in_memory_smallest || need_in_memory_largest;

  storage::FrontierInfo result;
  auto update = [](const storage::UserFrontiersPtr& user_frontiers,
                   storage::UpdateUserValueType type, storage::UserFrontierPtr* out) {
    if (!user_frontiers) {
      return;
    }
    const auto& frontier =
        type == storage::UpdateUserValueType::kSmallest
            ? user_frontiers->Smallest() : user_frontiers->Largest();
    storage::UserFrontier::Update(&frontier, type, out);
  };
  auto update_in_memory = [&](const storage::UserFrontiersPtr& user_frontiers) {
    if (need_in_memory_smallest) {
      update(user_frontiers, storage::UpdateUserValueType::kSmallest, &result.in_memory.smallest);
    }
    if (need_in_memory_largest) {
      update(user_frontiers, storage::UpdateUserValueType::kLargest, &result.in_memory.largest);
    }
  };

  std::lock_guard lock(mutex_);
  VLOG_WITH_PREFIX_AND_FUNC(5) << "immutable_chunks: " << AsString(immutable_chunks_);

  for (const auto& chunk : immutable_chunks_) {
    if (chunk->IsInManifest()) {
      if (need_flushed) {
        update(chunk->applied_frontiers, storage::UpdateUserValueType::kLargest, &result.flushed);
      }
    } else if (need_in_memory) {
      update_in_memory(chunk->applied_frontiers);
      update_in_memory(chunk->registered_frontiers);
    }
  }
  // A mutable chunk without entries could still hold the frontiers of empty inserts.
  if (need_in_memory && mutable_chunk_) {
    update_in_memory(mutable_chunk_->applied_frontiers);
    update_in_memory(mutable_chunk_->registered_frontiers);
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
storage::UserFrontierPtr VectorLSM<Vector, DistanceResult>::GetFlushedFrontier() {
  return GetFrontiers(storage::FrontierKinds{storage::FrontierKind::kFlushed}).flushed;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
storage::UserFrontierRange VectorLSM<Vector, DistanceResult>::GetInMemoryFrontiers() {
  return GetFrontiers(storage::FrontierKinds{
      storage::FrontierKind::kInMemorySmallest,
      storage::FrontierKind::kInMemoryLargest}).in_memory;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
storage::FlushAbility VectorLSM<Vector, DistanceResult>::GetFlushAbility(
    storage::IncludeMemTableWithoutEntries include_without_entries) {
  std::lock_guard lock(mutex_);
  for (const auto& chunk : immutable_chunks_) {
    if (!chunk->IsInManifest()) {
      return storage::FlushAbility::kAlreadyFlushing;
    }
  }
  if (MutableChunkHasNewData(include_without_entries)) {
    return storage::FlushAbility::kHasNewData;
  }
  return storage::FlushAbility::kNoNewData;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::MutableChunkHasNewData(
    storage::IncludeMemTableWithoutEntries include_without_entries) const {
  if (!mutable_chunk_) {
    return false;
  }
  if (mutable_chunk_->HasNewData()) {
    return true;
  }
  return include_without_entries && mutable_chunk_->applied_frontiers != nullptr;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::GetFlushStatus() const {
  SharedLock lock(mutex_);
  return failed_status_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::TEST_PendingSaveTasks() const {
  SharedLock lock(mutex_);
  return pending_save_tasks_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::NumImmutableChunks() const {
  SharedLock lock(mutex_);
  return immutable_chunks_.size();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::NumSavedImmutableChunks() const {
  SharedLock lock(mutex_);
  return std::ranges::count_if(
      immutable_chunks_,
      [](auto&& chunk) { return chunk->IsInManifest() || chunk->IsOnDisk(); });
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
uint64_t VectorLSM<Vector, DistanceResult>::OnDiskSize() const {
  SharedLock lock(mutex_);
  uint64_t result = 0;
  for (const auto& chunk : immutable_chunks_) {
    result += chunk->file_size();
  }
  return result;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
std::optional<uint64_t> VectorLSM<Vector, DistanceResult>::MinSerialNo() const {
  SharedLock lock(mutex_);
  auto it = std::ranges::min_element(immutable_chunks_, {}, [](const auto& chunk) {
    return chunk->file ? chunk->file->serial_no() : std::numeric_limits<uint64_t>::max();
  });

  // Need to check both conditions to exclude the case when the chunk has no file
  // but was returned by the min_element by max().
  if (it == immutable_chunks_.end() || !(*it)->file) {
    return std::nullopt;
  }

  return (*it)->file->serial_no();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Env* VectorLSM<Vector, DistanceResult>::TEST_GetEnv() const {
  return env_;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::InsertTasksSoftLimitReached() const {
  const auto percentage = FLAGS_vector_index_insert_tasks_soft_limit_percentage;
  if (percentage == 0 || !insert_registry_) {
    return false;
  }
  // With vector_index_max_insert_tasks at 0, the limit is any write task.
  const auto num_write_tasks = insert_registry_->NumWriteTasks();
  return num_write_tasks > 0 &&
         num_write_tasks * 100 >= FLAGS_vector_index_max_insert_tasks * percentage;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::SetInsertsWaitForFreeTasks(WaitForFreeTasks value) {
  inserts_wait_for_free_tasks_.store(value.get(), std::memory_order_release);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::TEST_HasBackgroundInserts() const {
  return insert_registry_->HasRunningTasks();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::TEST_HasCompactions() const {
  SharedLock lock(compaction_tasks_mutex_);
  return !compaction_tasks_.empty();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
size_t VectorLSM<Vector, DistanceResult>::TEST_NextManifestFileNo() const {
  SharedLock lock(mutex_);
  return next_manifest_file_no_;
}

// Get the file size of the chunk with the highest serial number.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
uint64_t VectorLSM<Vector, DistanceResult>::TEST_LatestChunkSize() const {
  return TEST_LatestChunkFileSizes().total();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
VectorLSMChunkFileSizes VectorLSM<Vector, DistanceResult>::TEST_LatestChunkFileSizes() const {
  SharedLock lock(mutex_);
  CHECK(!immutable_chunks_.empty());
  auto it_chunk = std::ranges::max_element(immutable_chunks_, {}, &ImmutableChunk::serial_no);
  const auto& file = (*it_chunk)->file;
  return file ? file->file_sizes() : VectorLSMChunkFileSizes();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
DistanceResult VectorLSM<Vector, DistanceResult>::Distance(
    const Vector& lhs, const Vector& rhs) const {
  if (!NormalizesQueries()) {
    return options_.vector_index_traits->Distance(lhs, rhs);
  }
  // The vectors are not normalized, e.g. the query and an uncommitted row. Cosine kernels would
  // return NaN for extreme ones, so normalize them for the inner product traits.
  auto normalized_lhs = lhs;
  Normalize(normalized_lhs);
  auto normalized_rhs = rhs;
  Normalize(normalized_rhs);
  return options_.normalized_vector_index_traits->Distance(normalized_lhs, normalized_rhs);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::NewChunkTraits() const -> const VectorIndexTraits& {
  return NormalizesVectors() ? options_.normalized_vector_index_traits
                             : options_.vector_index_traits;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
const Vector& VectorLSM<Vector, DistanceResult>::PreparedVector(
    const Vector& vector, Vector& buffer) const {
  if (!NormalizesQueries()) {
    return vector;
  }
  buffer = vector;
  Normalize(buffer);
  return buffer;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::PrepareVector(Vector& vector) const {
  if (NormalizesVectors()) {
    Normalize(vector);
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::Normalize(Vector& vector) {
  if constexpr (std::is_same_v<typename Vector::value_type, float>) {
    NormalizeVector(vector);
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::FlushesRetiredUnlocked() const {
  return pending_save_tasks_ == 0 &&
         (updates_queue_.empty() || !failed_status_.ok() || IsDestroyed());
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::IsDestroyed() const {
  return insert_registry_ && insert_registry_->IsCancelled();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::WaitForUpdatesQueueEmpty() {
  UniqueLock lock(mutex_);
  while (!FlushesRetiredUnlocked()) {
    if (updates_queue_empty_cv_.wait_for(lock, 1s) == std::cv_status::timeout) {
      LOG_WITH_PREFIX(WARNING)
          << "Long wait for vector LSM flush queue, chunks left: "
          << std::max(updates_queue_.size(), pending_save_tasks_);
    }
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::StartFlushDrain(FlushMutableChunk flush) {
  if (flush) {
    // A failure is left to the flush of the operation itself, which reports it.
    WARN_NOT_OK(Flush(/* wait= */ false), LogPrefix() + "Start flush drain");
  }
  if (insert_registry_) {
    insert_registry_->AdvanceEpoch();
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
bool VectorLSM<Vector, DistanceResult>::FlushDrained() {
  if (insert_registry_ && insert_registry_->HasTasksInOlderEpochs()) {
    return false;
  }
  std::lock_guard lock(mutex_);
  return FlushesRetiredUnlocked();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::WaitForFlush() {
  // TODO(vector_index) Don't wait flushes that started after this call.

  // Inserts that start after DoFlush allocate a new mutable chunk and never join updates_queue_.
  // CreateSplitChildTablet's Flush(kSync) is Flush(wait=false) then this wait; it must still
  // drain those tasks or CompleteShutdown can block on them after the split.
  if (insert_registry_) {
    insert_registry_->AdvanceEpochAndWait();
  }

  // Also covers the original DoFlush chunk, and a waited insert that RollChunk -> DoFlush.
  WaitForUpdatesQueueEmpty();
  return GetFlushStatus();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
typename VectorLSM<Vector, DistanceResult>::CompactionScope
VectorLSM<Vector, DistanceResult>::PickChunksForFullCompaction() const {
  CompactionScope scope;

  // The collection of immutable chunks is sorted by order_no. Let's start from the beginning
  // and grab a continuous interval of the manifested chunks.
  {
    SharedLock lock(mutex_);
    scope.reserve(immutable_chunks_.size());
    for (const auto& chunk : immutable_chunks_) {
      if (!scope.TryLock(chunk)) {
        break;
      }
      VLOG_WITH_PREFIX(1) << "Manual compaction picking " << chunk->ToShortString();
    }
  }

  return scope;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
typename VectorLSM<Vector, DistanceResult>::CompactionScope
VectorLSM<Vector, DistanceResult>::PickChunksReadyForCompaction(
    size_t begin_idx, size_t end_idx, const std::string& reason) const {
  DCHECK_LE(end_idx, immutable_chunks_.size());
  DCHECK_LE(begin_idx, end_idx);

  CompactionScope scope;
  scope.reserve(end_idx - begin_idx);
  for (size_t idx = begin_idx; idx != end_idx; ++idx) {
    const auto& chunk = immutable_chunks_[idx];
    if (scope.TryLock(chunk)) {
      LOG_WITH_PREFIX(INFO) << reason << " picking " << chunk->ToShortString();
    } else {
      // It is not expected to happen.
      LOG_WITH_PREFIX(DFATAL) << reason << " failed to pick " << AsString(chunk);
      break;
    }
  }

  return scope;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
typename VectorLSM<Vector, DistanceResult>::CompactionScope
VectorLSM<Vector, DistanceResult>::PickChunksBySizeAmplification() const {
  // Percentage flexibility while reducing size amplification.
  const auto ratio = FLAGS_vector_index_compaction_size_amp_max_percent;
  if (ratio < 0) {
    VLOG_WITH_PREFIX(2) << "Size amplification compactions disabled by gflag";
    return {};
  }

  // Find base chunk: the very first chunk with data on disk.
  uint64_t base_chunk_size = 0;
  auto base_chunk_it = immutable_chunks_.begin();
  for (; base_chunk_it != immutable_chunks_.end(); ++base_chunk_it) {
    const auto& base_chunk = *base_chunk_it;
    if (!base_chunk->ReadyForCompaction()) {
      VLOG_WITH_PREFIX(2)
          << "Size amp not needed, stopping at base chunk not ready for compaction "
          << base_chunk->ToShortString();
      return {};
    }

    base_chunk_size = base_chunk->file_size();
    if (base_chunk_size) {
      VLOG_WITH_PREFIX(3) << "Size amp base candidate " << base_chunk->ToShortString();
      break;
    }
  }

  // Get the longest span of the candidates ready for the compaction.
  const auto max_width = SizeAmpCompactionMaxMergeWidth();
  size_t num_candidates_on_disk = 1; // Account base chunk.
  uint64_t candidates_size = 0;
  auto candidate_end = base_chunk_it + 1;
  for (; candidate_end != immutable_chunks_.end(); ++candidate_end) {
    if (num_candidates_on_disk >= max_width) {
        VLOG_WITH_PREFIX(3) << Format("Size amp reached max number of candidates ($0)", max_width);
        break;
    }

    const auto& candidate = *candidate_end;
    if (!candidate->ReadyForCompaction()) {
      VLOG_WITH_PREFIX(3)
          << "Size amp stopping at chunk not ready for compaction " << candidate->ToShortString();
      break;
    }

    const auto size = candidate->file_size();
    candidates_size += size;
    num_candidates_on_disk += size != 0;
    VLOG_WITH_PREFIX(3) << "Size amp candidate " << candidate->ToShortString();
  }

  if (num_candidates_on_disk < SizeAmpCompactionMinMergeWidth()) {
    VLOG_WITH_PREFIX(2) << Format("Size amp not needed due to not enough candidates on disk");
  }

  // Size amplification == percentage of additional size: [candidates size / base size] >= ratio.
  if (candidates_size * 100 < ratio * base_chunk_size) {
    VLOG_WITH_PREFIX(2) << Format(
        "Size amp not needed, newer chunks total size: $0 bytes, "
        "earliest chunk size: $1 bytes, size amplification percent: $2",
        candidates_size, base_chunk_size, ratio);
    return {};
  }

  LOG_WITH_PREFIX(INFO) << Format(
      "Size amp needed, newer chunks total size: $0 bytes, "
      "earliest chunk size: $1 bytes, size amplification percent: $2",
      candidates_size, base_chunk_size, ratio);
  return PickChunksReadyForCompaction(
      /* begin_idx = */ 0, std::distance(immutable_chunks_.begin(), candidate_end), "Size amp");
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
typename VectorLSM<Vector, DistanceResult>::CompactionScope
VectorLSM<Vector, DistanceResult>::PickChunksBySizeRatio() const {
  const auto ratio = FLAGS_vector_index_compaction_size_ratio_percent;
  if (ratio <= -100) {
    VLOG_WITH_PREFIX(2) << "Size ratio compactions disabled by gflag";
    return {};
  }

  const auto min_width = SizeRatioCompactionMinMergeWidth();
  if (immutable_chunks_.size() < min_width) {
    VLOG_WITH_PREFIX(2) << "Size ratio compactions not needed, not enough candidates";
    return {};
  }

  const auto max_width = SizeRatioCompactionMaxMergeWidth();
  const uint64_t always_include_size_threshold =
      FLAGS_vector_index_compaction_always_include_size_threshold;

  auto candidate_end_idx = immutable_chunks_.size();
  auto candidate_begin_idx = candidate_end_idx;
  size_t num_candidates_on_disk = 0;

  // Adjust end iterator to stop if there's not enough chunks.
  auto rend = immutable_chunks_.rend() - min_width + 1;
  for (auto it = immutable_chunks_.rbegin(); it != rend; ++it) {
    if (!(*it)->ReadyForCompaction()) {
      continue;
    }

    auto candidate_size = (*it)->file_size();
    num_candidates_on_disk = candidate_size != 0;
    VLOG_WITH_PREFIX(3) << "Size ratio candidate " << (*it)->ToShortString();

    // Check if the succeeding chunks need compaction.
    auto succeeding_it = it + 1;
    for (; succeeding_it != immutable_chunks_.rend(); ++succeeding_it) {
      if (num_candidates_on_disk >= max_width) {
        VLOG_WITH_PREFIX(3)
            << Format("Size ratio reached max number of candidates ($0)", max_width);
        break;
      }

      if (!(*succeeding_it)->ReadyForCompaction()) {
        VLOG_WITH_PREFIX(3)
            << "Size ratio stopping at candidate not ready for compaction "
            << (*succeeding_it)->ToShortString();
        break;
      }

      const auto succeeding_size = (*succeeding_it)->file_size();

      // It is a valid case when a candidate has no file on disk, e.g. for metadata updates. Also
      // let's pick small chunks without checking the criteria is met.
      if (num_candidates_on_disk && (succeeding_size > always_include_size_threshold)) {
        // Pick files if the total/last candidate chunk size (increased by the specified ratio) is
        // still larger than the next candidate chunk.
        double max_expected_size = candidate_size * (100.0 + ratio) / 100.0;
        if (max_expected_size < static_cast<double>(succeeding_size)) {
          VLOG_WITH_PREFIX(3)
              << "Size ratio stopping at candidate not meet the size criteria "
              << (*succeeding_it)->ToShortString();
          break;
        }
      }

      candidate_size += succeeding_size;
      num_candidates_on_disk += succeeding_size != 0;
      VLOG_WITH_PREFIX(3) << "Size ratio candidate " << (*succeeding_it)->ToShortString();
    }

    // Found a series of consecutive chunks that need compaction.
    if (num_candidates_on_disk >= min_width) {
      candidate_end_idx = std::distance(immutable_chunks_.begin(), it.base());

      // We either reach the end or stop on the chunk that does not meet the criteria.
      candidate_begin_idx = std::distance(immutable_chunks_.begin(), succeeding_it.base());
      break;
    }
  }

  if (candidate_begin_idx == immutable_chunks_.size()) {
    VLOG_WITH_PREFIX(2) << Format("Size ratio not needed, size ratio percent: $0", ratio);
    return {};
  }

  LOG_WITH_PREFIX(INFO) << Format("Size ratio needed, size ratio percent: $0", ratio);
  return PickChunksReadyForCompaction(candidate_begin_idx, candidate_end_idx, "Size ratio");
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
typename VectorLSM<Vector, DistanceResult>::CompactionScope
VectorLSM<Vector, DistanceResult>::PickChunksForCompaction(CompactionType type) const {
  // Parallel compactions could otherwise both see the same chunks as ready and race on locking
  // them.
  std::lock_guard pick_lock(pick_chunks_mutex_);
  if (type == CompactionType::kManual) {
    return PickChunksForFullCompaction();
  }

  SharedLock lock(mutex_);
  if (auto chunks = PickChunksBySizeAmplification(); !chunks.empty()) {
    return chunks;
  }

  if (auto chunks = PickChunksBySizeRatio(); !chunks.empty()) {
    return chunks;
  }

  // TODO(vector_index): Size amplification and size ratio are within configured limits.
  // If max read amplification exceeds configured limits, then force compaction to reduce
  // the number of chunks without looking at file size ratio. Refer to original RocksDB:
  // https://github.com/facebook/rocksdb/blob/main/db/compaction/compaction_picker_universal.cc
  return {};
}

namespace {

Status PopulateMergeTasks(
    auto& tasks, size_t num_vectors_per_task, size_t& num_remaining, auto& source_iterator) {
  DCHECK(source_iterator.Valid());
  for (auto tasks_it = tasks.begin(); tasks_it != tasks.end(); ++tasks_it) {
    size_t num_vectors_added_in_task = 0;
    while (num_vectors_added_in_task < num_vectors_per_task) {
      if ((num_remaining == 0) || !VERIFY_RESULT(source_iterator.Next())) {
        return Status::OK();
      }
      tasks_it->Add(std::move(*source_iterator).ToOwned());
      ++num_vectors_added_in_task;
      --num_remaining;
    }
  }
  return Status::OK();
}

} // namespace

// An iterator that merges multiple vector index iterators and filters out entries.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSM<Vector, DistanceResult>::MergingIterator {
 public:
  using LSM = VectorLSM<Vector, DistanceResult>;
  using VectorIndex = typename LSM::VectorIndex;
  using VectorIndexPtr = typename LSM::VectorIndexPtr;
  using InnerIterator = typename VectorIndex::Iterator;
  using Iterator = typename ImmutableChunkPtrs::const_iterator;
  using ValueType = typename VectorIndex::IteratorValue;

  MergingIterator(
      const LSM& lsm, const ImmutableChunkPtrs& chunks, VectorLSMMergeFilter& filter,
      CompactionDeletions& deletions)
      : lsm_(lsm), chunks_(chunks), filter_(filter), deletions_(deletions),
        outer_it_(chunks_.begin()) {
    // Seed frontiers from the first chunk so the first Merger::ResetFrontiers() call
    // returns them as part of the first output chunk's frontiers.
    ResetFrontiers();
  }

  // Returns true if Next() can be called.
  bool Valid() const {
    return outer_it_ != chunks_.end();
  }

  // Whether reading one of the input chunks failed.
  bool input_failed() const {
    return input_failed_;
  }

  const VectorLSMMergeFilter& filter() const {
    return filter_;
  }

  // The number of vectors skipped as deleted at or below the cutoff, or written above the hybrid
  // time filter of their chunk.
  size_t num_deleted() const {
    return num_deleted_;
  }

  ValueType& operator*() {
    DCHECK(value_.has_value());
    return *value_;
  }

  ValueType* operator->() {
    DCHECK(value_.has_value());
    return &(*value_);
  }

  Result<bool> Next() {
    bool reset_inner_iterator = !inner_it_;
    while (Valid()) {
      if (VERIFY_RESULT(InnerNext(reset_inner_iterator))) {
        return true;
      }

      ++outer_it_;
      if (!Valid()) {
        break;
      }
      UpdateFrontiers();
      reset_inner_iterator = true;
    }

    value_.reset();
    return false;
  }

  bool FrontiersUpdated() const {
    return frontiers_updated_;
  }

  // Returns current frontiers merged by iterating over chunks and resets frontiers to
  // the current chunk frontiers.
  storage::UserFrontiersPtr ResetFrontiers() {
    storage::UserFrontiersPtr result;
    std::swap(result, frontiers_);
    if (Valid()) {
      UpdateFrontiers();
      // The previous output already has the frontiers of the current chunk.
      const auto& drop_non_idempotent = lsm_.options_.drop_non_idempotent_frontiers;
      if (result && drop_non_idempotent) {
        drop_non_idempotent(*frontiers_);
      }

      // Resetting because we need to track the frontiers update state after this call.
      frontiers_updated_ = false;
    }
    return result;
  }

  size_t GetOrderNo() const {
    return Valid() ? (*outer_it_)->order_no : chunks_.size() ? chunks_.back()->order_no : 0;
  }

  size_t GetNumVectors() const {
    if (!cached_num_vectors_.has_value()) {
      size_t num_vectors = 0;
      for (const auto& chunk : chunks_) {
        num_vectors += chunk->index ? chunk->index->Size() : 0;
      }
      cached_num_vectors_ = num_vectors;
    }
    return *cached_num_vectors_;
  }

 private:
  // Outer iterator must be valid and advanced to the next chunk if necessary. To prevent
  // the infinite loop of the inner iterator, the method accepts a flag to explicitly indicate
  // if the inner iterator should be reset (it is expected to be true on the outer iterator move).
  // Returns true if the inner iterator advanced to the next vector which passes the filter.
  Result<bool> InnerNext(bool reset_inner_iterator) {
    // 1. Setup/advance inner iterator.
    if (reset_inner_iterator) {
      // Sanity check.
      DCHECK(Valid());

      // Outer iterator may have no index (for example, for frontiers only update).
      if (!(*outer_it_)->index) {
        return false;
      }
      inner_it_ = (*outer_it_)->index->CreateIterator();
    } else if (inner_it_->Valid()) {
      inner_it_->Next();
    }

    // 2. Find a vector which passes the filter and update the value_ only in case of success.
    ValueType current_value;
    while (inner_it_->Valid()) {
      current_value = inner_it_->Entry();
      auto above = AboveHybridTimeFilter(
          lsm_.options_.write_time_extractor, (*outer_it_)->hybrid_times.filter,
          current_value.payload);
      if (!above.ok()) {
        input_failed_ = true;
        return above.status();
      }
      if (*above) {
        ++num_deleted_;
        inner_it_->Next();
        continue;
      }
      auto deleted = deletions_.IsDeleted(current_value.vector_id);
      if (!deleted.ok()) {
        input_failed_ = true;
        return deleted.status();
      }
      if (*deleted) {
        ++num_deleted_;
        inner_it_->Next();
        continue;
      }
      auto decision = filter_.Filter(current_value.vector_id, current_value.payload);
      if (decision == storage::FilterDecision::kKeep) {
        value_ = std::move(current_value);
        if (!(*outer_it_)->vectors_normalized) {
          lsm_.PrepareVector(value_->vector);
        }
        return true;
      }
      inner_it_->Next();
    }

    auto status = inner_it_->status();
    if (!status.ok()) {
      input_failed_ = true;
      return status;
    }
    return false;
  }

  // The caller must guarantee that the current outer iterator is valid.
  void UpdateFrontiers() {
    DCHECK(Valid());

    // Sanity check for the invariant that applied_frontiers are non-null: only manifested chunks
    // are compaction inputs, and flush and manifest load always attach user frontiers to the
    // immutable chunks (refer to `ImmutableChunk::AddToUpdate`).
    DCHECK((*outer_it_)->applied_frontiers);

    storage::UpdateFrontiers(frontiers_, *(*outer_it_)->applied_frontiers);
    frontiers_updated_ = true;
  }

  const LSM& lsm_;
  const ImmutableChunkPtrs& chunks_;
  VectorLSMMergeFilter& filter_;
  CompactionDeletions& deletions_;
  Iterator outer_it_;
  std::unique_ptr<InnerIterator> inner_it_;
  std::optional<ValueType> value_ { std::nullopt };
  storage::UserFrontiersPtr frontiers_;
  bool frontiers_updated_ = false;
  mutable std::optional<size_t> cached_num_vectors_ { std::nullopt };
  bool input_failed_ = false;
  size_t num_deleted_ = 0;
};

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class VectorLSM<Vector, DistanceResult>::Merger {
 public:
  using LSM = VectorLSM<Vector, DistanceResult>;
  using VectorIndexPtr = typename LSM::VectorIndexPtr;
  using Iterator = typename LSM::MergingIterator;
  using MergeRegistry = VectorLSMMergeRegistry<Vector, DistanceResult>;

  Merger(LSM& lsm, MergeRegistry& merge_registry, PriorityThreadPoolSuspender* suspender)
      : lsm_(lsm), merge_registry_(merge_registry), suspender_(suspender) {
  }

  // The kept deletions go to the first output chunk.
  Result<ImmutableChunkPtrs> Merge(
      Iterator& input_it, size_t max_vectors_per_output_chunk, CompactionDeletions& deletions) {
    ImmutableChunkPtrs merged_chunks;
    auto kept_deletions = std::move(deletions.kept);

    // When the merge fails, the output chunks saved so far never reach the manifest.
    auto delete_saved_files = MarkChunkFilesObsoleteOnExit(merged_chunks);

    // Calculate number of vectors per chunk.
    const auto input_size = input_it.GetNumVectors();
    const auto num_vectors_per_chunk = max_vectors_per_output_chunk == 0 ?
        input_size : std::min(input_size, max_vectors_per_output_chunk);

    auto do_merge = merge_registry_.MaxCapacity() == 0
        ? &Merger::DoMerge : &Merger::DoMergeWithThreadPool;

    // While there's something to read. All the underlying calls must hold the invariant that
    // input iterator is already positioned to the next vector.
    while (input_it.Valid()) {
      VectorIndexPtr merged_index;
      if (num_vectors_per_chunk != 0) {
        merged_index = VERIFY_RESULT(lsm_.CreateVectorIndex(
            num_vectors_per_chunk, rocksdb::Cache::ReservationMode::kAlways));
      }

      // The first output chunk keeps the deletions, also when it has no vectors. Its index takes
      // them before the merge, so they are tracked meanwhile.
      if (!kept_deletions.empty()) {
        if (!merged_index) {
          merged_index = VERIFY_RESULT(lsm_.CreateVectorIndex(
              /* capacity= */ 1, rocksdb::Cache::ReservationMode::kAlways));
        }
        RETURN_NOT_OK(merged_index->SetSortedDeletions(std::exchange(kept_deletions, {})));
      }

      if (num_vectors_per_chunk == 0) {
        // input_size is 0, so no input chunk holds a vector. Next() walks all remaining
        // chunks to accumulate their frontiers and must find nothing.
        const bool has_vectors = VERIFY_RESULT(input_it.Next());
        RSTATUS_DCHECK(
            !has_vectors, IllegalState, "Merge input has vectors, but none were counted");
      } else {
        RETURN_NOT_OK(std::invoke(do_merge, this, input_it, num_vectors_per_chunk, merged_index));

        if (TEST_sleep_on_merged_chunk_populated) {
          SleepFor(TEST_sleep_on_merged_chunk_populated);
        }
      }

      LOG_WITH_PREFIX(INFO) << "Chunks merge done [vectors: "
                            << (merged_index ? merged_index->Size() : 0) << ", deletions: "
                            << (merged_index ? merged_index->NumDeletions() : 0) << "]";

      // If nothing got merged into the index, probably all vectors are read or are outdated.
      // But the chunk may still be required to not lose the merged frontiers.
      VectorLSMFileMetaDataPtr merged_index_file;
      if (!merged_index || (merged_index->Size() == 0 && merged_index->NumDeletions() == 0)) {
        // The expectation here is that input iterator is already at the end.
        RSTATUS_DCHECK(!input_it.Valid(), IllegalState, "Input iterator must be at the end");
        // A frontiers-only output chunk needs no index, and an empty one would keep its
        // reservation for as long as the chunk lives.
        merged_index.reset();
      } else {
        // Check shutting down in progress before saving new vector index on disk.
        RETURN_NOT_OK(lsm_.RUNNING_STATUS());

        Status test_status;
        TEST_SYNC_POINT_CALLBACK("VectorLSM::Merger::Merge:BeforeSave", &test_status);
        RETURN_NOT_OK(test_status);

        // Save index to disk, the index may be updated to a different structure.
        VectorIndexPtr new_index;
        std::tie(merged_index_file, new_index) = VERIFY_RESULT(
            lsm_.SaveIndexToFile(*merged_index, lsm_.NextSerialNo()));
        if (new_index) {
          merged_index = new_index;
        }
      }

      if (merged_index_file || merged_chunks.empty() || input_it.FrontiersUpdated()) {
        // Get current merged frontiers and make sure they are not empty.
        auto merged_frontiers = input_it.ResetFrontiers();
        DCHECK_ONLY_NOTNULL(merged_frontiers.get());
        if (deletions.output_frontier) {
          merged_frontiers->Largest().Update(
              *deletions.output_frontier, storage::UpdateUserValueType::kLargest);
        }

        auto output_times = deletions.output_times;
        if (!merged_index || !merged_index->Size()) {
          output_times.min_vector = HybridTime::kInvalid;
        } else if (output_times.min_vector) {
          // The filter could drop the vectors written up to some time.
          output_times.min_vector.MakeAtLeast(input_it.filter().MinKeptVectorHybridTime());
        }
        // Create new immutable chunk and add it to the list of new chunks.
        merged_chunks.push_back(std::make_shared<ImmutableChunk>(
            input_it.GetOrderNo(), lsm_.NormalizesVectors(), std::move(merged_index_file),
            std::move(merged_index), std::move(merged_frontiers), ImmutableChunkState::kOnDisk,
            output_times));
      }
    }

    RSTATUS_DCHECK(
        kept_deletions.empty(), IllegalState,
        "Merge input ended before the deletions were written");

    delete_saved_files.Cancel();
    return merged_chunks;
  }

 private:
  const std::string& LogPrefix() const {
    return lsm_.LogPrefix();
  }

  Status DoMerge(
      Iterator& source_iterator, size_t num_vectors_to_merge, VectorIndexPtr target_index) {
    // Let's be more conservative and don't check shutdown status on every inserted vector.
    const size_t min_iterations_to_check_shutdown =
        std::min<size_t>(2, 200000 / target_index->Dimensions());
    size_t num_iterations_to_check_shutdown = min_iterations_to_check_shutdown;

    // Adding all input vectors to the target index, filtering outdated vectors out.
    size_t num_vectors_added = 0;
    while ((num_vectors_added < num_vectors_to_merge) && VERIFY_RESULT(source_iterator.Next())) {
      RETURN_NOT_OK(target_index->Insert(
          source_iterator->vector_id, source_iterator->vector, source_iterator->payload));
      ++num_vectors_added;

      if (--num_iterations_to_check_shutdown == 0) {
        RETURN_NOT_OK(lsm_.RUNNING_STATUS());
        MaybeYield();
        TEST_SYNC_POINT("VectorLSM::DoMerge:Checkpoint");
        num_iterations_to_check_shutdown = min_iterations_to_check_shutdown;
      }
    }

    return Status::OK();
  }

  Status DoMergeWithThreadPool(
      Iterator& source_iterator, size_t num_vectors_to_merge, VectorIndexPtr target_index) {
    size_t num_total_tasks = ceil_div<size_t>(num_vectors_to_merge, FLAGS_vector_index_task_size);
    const size_t num_vectors_per_task = ceil_div(num_vectors_to_merge, num_total_tasks);

    size_t num_scheduled_tasks = 0;
    std::atomic<size_t> num_completed_tasks = 0;
    StatusHolder failure;

    size_t num_remaining_vectors = num_vectors_to_merge;
    while (num_remaining_vectors > 0 && source_iterator.Valid()) {
      // The actual vector inserts run on a separate (insert) thread pool; this loop only schedules
      // them and otherwise sleeps waiting for registry capacity, so yield the priority pool worker
      // to higher priority tasks (e.g. flushes) instead of holding it for the whole merge.
      MaybeYield();

      // On shutdown stop scheduling, but fall through to the wait loop below so all already
      // scheduled tasks are drained before this frame (and `num_completed_tasks`) goes away.
      if (lsm_.IsShuttingDown()) {
        break;
      }

      // After a failed input read or insert the merged index is incomplete, so stop scheduling; the
      // failure is returned once the scheduled tasks are drained.
      if (!failure.GetStatus().ok()) {
        break;
      }

      auto tasks_result = merge_registry_.AllocateTasks(
          num_total_tasks, target_index,
          [&num_completed_tasks, &failure](const Status& status) {
            failure.UpdateError(status);
            // Must stay last: once all tasks are counted, the waiting frame returns and destroys
            // failure. Release pairs with the acquire in the wait loop below, so the frame sees it.
            num_completed_tasks.fetch_add(1, std::memory_order::release);
          });
      // Not VERIFY_RESULT: tasks from earlier batches may still be running, and returning now
      // would destroy what their callbacks use. Stop scheduling, drain, and report it below.
      if (!tasks_result.ok()) {
        failure.UpdateError(tasks_result.status());
        break;
      }
      auto tasks = std::move(*tasks_result);

      VLOG_WITH_PREFIX(3) << "Allocated " << tasks.size() << " merge tasks";

      if (tasks.empty()) {
        std::this_thread::sleep_for(200ms);
        continue;
      }
      num_total_tasks -= tasks.size();

      // Allocated tasks are executed even when reading the input fails, see below.
      failure.UpdateError(PopulateMergeTasks(
          tasks, num_vectors_per_task, num_remaining_vectors, source_iterator));

      // `tasks` is now counted in the merge registry. Once allocated they must always be executed:
      // the registry only tracks executed tasks via active_tasks_, so dropping an allocated batch
      // before executing it would leak its reserved capacity and hang the registry's Shutdown(). A
      // shutdown check here would be racy (shutdown could start right after it), so we do not bail
      // mid-batch -- the loop checks IsShuttingDown() at the top before allocating the next batch.
      TEST_SYNC_POINT("VectorLSM::DoMergeWithThreadPool:AfterAllocate");

      num_scheduled_tasks += tasks.size();
      merge_registry_.ExecuteTasks(tasks);
    }

    // Wait for everything got merged.
    while (num_scheduled_tasks != num_completed_tasks.load(std::memory_order::acquire)) {
      MaybeYield();
      std::this_thread::sleep_for(200ms);
    }

    // All scheduled tasks have completed, so it is now safe to propagate a shutdown that may have
    // broken the loop above.
    RETURN_NOT_OK(lsm_.RUNNING_STATUS());

    // The merged index is missing the vectors of a failed input read or of the failed tasks, so it
    // must not replace the compaction input.
    RETURN_NOT_OK_PREPEND(failure.GetStatus(), "Compaction merge failed");

    LOG_WITH_PREFIX(INFO) << "Chunks merge done via " << num_scheduled_tasks << " tasks";
    return Status::OK();
  }

  // Yields the priority thread pool worker to higher priority tasks if any are waiting. Called at
  // the existing per-step checkpoints of both merge paths so a long compaction does not hold its
  // worker (and starve flushes) for the whole merge. No-op when there is no suspender (the task is
  // not running on a priority pool worker).
  void MaybeYield() {
    if (suspender_) {
      suspender_->PauseIfNecessary();
    }
  }

  LSM& lsm_;
  MergeRegistry& merge_registry_;
  PriorityThreadPoolSuspender* suspender_;
};

// What a compaction needs to know about the chunks, read under VectorLSM::mutex_.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
struct VectorLSM<Vector, DistanceResult>::CompactionChunkState {
  // The cutoff stays at or below it, see GetCompactionChunkState.
  HybridTime max_cutoff = HybridTime::kMax;

  // The indexes with saved deletions of all chunks, and those of the input chunks.
  std::vector<ChunkIndex> saved_deletions;
  std::vector<ChunkIndex> input_deletions;

  // The hybrid times of the other chunks with vectors.
  std::vector<VectorLSMChunkHybridTimes> other_chunks;

  // The lowest min_vector and deletions_applied of the inputs with vectors.
  HybridTime inputs_min_vector;
  HybridTime inputs_deletions_applied = HybridTime::kMax;
};

template <IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::GetCompactionChunkState(
    const ImmutableChunkPtrs& input_chunks) const -> CompactionChunkState {
  std::unordered_set<const ImmutableChunk*> inputs;
  for (const auto& chunk : input_chunks) {
    inputs.insert(chunk.get());
  }
  CompactionChunkState result;
  auto keep_below = [&result](HybridTime min_deletion_hybrid_time) {
    if (min_deletion_hybrid_time != HybridTime::kMax) {
      result.max_cutoff.MakeAtMost(min_deletion_hybrid_time.Decremented());
    }
  };
  SharedLock lock(mutex_);
  result.saved_deletions.reserve(immutable_chunks_.size());
  result.other_chunks.reserve(immutable_chunks_.size() + 1);
  for (const auto& chunk : immutable_chunks_) {
    // A chunk is saved after the WAL is durable, see DoSaveChunk. The deletions not saved yet
    // could still be lost from it, then a chunk could keep the vector of a deletion it claims
    // applied. So the cutoff stays below them.
    const bool saved = chunk->state != ImmutableChunkState::kInMemory;
    const auto& times = chunk->hybrid_times;
    if (!saved) {
      keep_below(chunk->min_deletion_hybrid_time);
    } else if (chunk->index && chunk->index->NumDeletions()) {
      result.saved_deletions.push_back(
          { .index = chunk->index, .hybrid_time_filter = times.filter });
    }
    if (!inputs.contains(chunk.get())) {
      if (times.min_vector) {
        result.other_chunks.push_back(times);
      }
      continue;
    }
    if (times.min_vector) {
      result.inputs_min_vector.MakeAtMost(times.min_vector);
      result.inputs_deletions_applied.MakeAtMost(times.deletions_applied);
    }
    if (chunk->index && chunk->index->NumDeletions()) {
      result.input_deletions.push_back(
          { .index = chunk->index, .hybrid_time_filter = times.filter });
    }
  }
  if (mutable_chunk_) {
    keep_below(mutable_chunk_->min_deletion_hybrid_time);
    if (mutable_chunk_->min_vector_hybrid_time) {
      result.other_chunks.push_back({
        .min_vector = mutable_chunk_->min_vector_hybrid_time,
        .deletions_applied = HybridTime::kMin,
      });
    }
  }
  return result;
}

template <IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
auto VectorLSM<Vector, DistanceResult>::CollectCompactionDeletions(
    const ImmutableChunkPtrs& input_chunks) -> Result<CompactionDeletions> {
  CompactionDeletions result;
  // Before reading the chunks: every deletion at or below the cutoff is registered already.
  if (options_.deletions_cutoff) {
    auto cutoff = options_.deletions_cutoff();
    if (!cutoff.ok()) {
      LOG_WITH_PREFIX(WARNING) << "Compaction keeps the deleted vectors: " << cutoff.status();
    } else if (*cutoff >= HybridTime::kInvalid) {
      LOG_WITH_PREFIX(DFATAL) << "Deletions cutoff is not a regular time: " << *cutoff;
    } else {
      result.cutoff = *cutoff;
    }
  }

  auto chunks = GetCompactionChunkState(input_chunks);
  result.cutoff.MakeAtMost(chunks.max_cutoff);
  auto& output_times = result.output_times;
  output_times.min_vector = chunks.inputs_min_vector;
  if (result.cutoff != HybridTime::kMin) {
    result.lookup.Reserve(chunks.saved_deletions.size());
    for (auto& [index, hybrid_time_filter] : chunks.saved_deletions) {
      result.lookup.Add(std::move(index), hybrid_time_filter);
    }
  }
  // Each input removed the vectors deleted at or below its own time already.
  output_times.deletions_applied = chunks.inputs_deletions_applied == HybridTime::kMax
      ? result.cutoff : std::max(result.cutoff, chunks.inputs_deletions_applied);

  // A deletion above the hybrid time filter of its chunk is dropped: its row is back, e.g. after a
  // restore to a time below the deletion.
  // A deletion above the cutoff is of a vector this compaction keeps. A deletion at or below it
  // is still needed while another chunk could hold its vector: a chunk with a vector written at or
  // below the deletion, which no compaction removed the vectors deleted at that time from.
  const auto& other_chunks = chunks.other_chunks;
  for (const auto& [index, hybrid_time_filter] : chunks.input_deletions) {
    RETURN_NOT_OK(index->ForEachDeletion(
        [&result, &other_chunks, hybrid_time_filter](const VectorLSMDeletion& deletion) -> Status {
      const auto hybrid_time = deletion.hybrid_time;
      if (hybrid_time > hybrid_time_filter) {
        return Status::OK();
      }
      if (hybrid_time > result.cutoff ||
          std::ranges::any_of(other_chunks, [hybrid_time](const auto& chunk) {
            return chunk.min_vector <= hybrid_time && chunk.deletions_applied < hybrid_time;
          })) {
        result.kept.push_back(deletion);
      }
      return Status::OK();
    }));
  }
  SortDeletions(result.kept);
  return result;
}

template <IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<typename VectorLSM<Vector, DistanceResult>::ImmutableChunkPtrs>
VectorLSM<Vector, DistanceResult>::DoCompactChunks(
    CompactionContext& context, const ImmutableChunkPtrs& input_chunks,
    PriorityThreadPoolSuspender* suspender) {
  // Input chunks collection must be sorted by order_no and each chunk must be in manifest.
  DCHECK(!input_chunks.empty());

  size_t max_vectors_per_output_chunk = 0;
  auto [limit, info] = GetCompactionChunkMaxMemStoreBytes(options_.block_cache_capacity);
  if (limit) {
    max_vectors_per_output_chunk = EstimateNumVectorsForBytes(limit);
    LOG_IF_WITH_PREFIX(DFATAL, max_vectors_per_output_chunk == 0)
        << "Max vector per output chunks estimated to 0 for "
        << HumanReadableNumBytes::ToString(limit)
        << ", chunked compaction will be ineffective";
    info = Format(
        "$0, $1, up to $2 vectors per chunk",
        info, HumanReadableNumBytes::ToString(limit), max_vectors_per_output_chunk);
  }

  LOG_WITH_PREFIX(INFO)
      << "Compaction input [chunks: " << input_chunks.size() << "], output chunk limit: "
      << info;

  RSTATUS_DCHECK(options_.vector_merge_filter_factory,
      IllegalState, "Vector merge filter factory must be specified");
  auto merge_filter = VERIFY_RESULT(options_.vector_merge_filter_factory());

  auto deletions_result = CollectCompactionDeletions(input_chunks);
  if (!deletions_result.ok()) {
    context.damaged_input = deletions_result.status().IsCorruption();
    return deletions_result.status();
  }
  auto& deletions = *deletions_result;
  const auto history_cutoff = std::max(deletions.cutoff, merge_filter->HistoryCutoff());
  if (options_.compaction_frontier && history_cutoff != HybridTime::kMin) {
    deletions.output_frontier = options_.compaction_frontier(history_cutoff);
  }
  const auto num_kept_deletions = deletions.kept.size();

  MergingIterator merge_iterator(*this, input_chunks, *merge_filter, deletions);

  Merger merger(*this, *this->merge_registry_, suspender);
  auto merge_result = merger.Merge(merge_iterator, max_vectors_per_output_chunk, deletions);
  if (!merge_result.ok()) {
    context.damaged_input = merge_iterator.input_failed() && merge_result.status().IsCorruption();
    return merge_result.status();
  }
  auto merged_chunks = std::move(*merge_result);

  LOG_WITH_PREFIX(INFO)
      << "Compacted into " << merged_chunks.size() << " chunks, removed "
      << merge_iterator.num_deleted() << " dead vectors, deletions cutoff: " << deletions.cutoff
      << ", kept " << num_kept_deletions << " deletions";

  return merged_chunks;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::DoCompact(
    CompactionContext& context, CompactionScope&& scope,
    PriorityThreadPoolSuspender* suspender) {
  RETURN_NOT_OK(RUNNING_STATUS());
  RSTATUS_DCHECK(!scope.empty(), InvalidArgument, "Compaction scope must be specified");
  VLOG_WITH_PREFIX(2) << "Picked chunks: " << AsString(scope);

  // Measures the time of the whole compaction operation: merging the input chunks,
  // writing the merged chunk to disk, updating the manifest, swapping the in-memory chunk
  // collection and triggering obsolete file cleanup.
  const auto compact_start = MonoTime::Now();
  auto merged_chunks = VERIFY_RESULT(DoCompactChunks(context, scope.chunks(), suspender));

  // Until the manifest references the output chunks, a failure below must delete their files.
  auto delete_merged_files = MarkChunkFilesObsoleteOnExit(merged_chunks);

  uint64_t compact_read_bytes = 0;
  uint64_t compact_write_bytes = 0;
  if (metrics_) {
    for (const auto& chunk : scope.chunks()) {
      compact_read_bytes += chunk->file_size();
    }
    // TODO(vector_index): include metadata file update in write metrics.
    for (const auto& chunk : merged_chunks) {
      compact_write_bytes += chunk->file_size();
    }
  }

  // A new chunk must be in a manifested state to put into the immutable chunks collection to
  // keep the data consistence, as the old chunks are in manifested state. This means, manifest
  // file update should be done before in-memory structure update.

  TEST_SYNC_POINT_CALLBACK(
      "VectorLSM::DoCompact:Merged", const_cast<CompactionType*>(&context.type));

  // Lock manifest file for writes to be able to not miss any upcoming chunk.
  // TODO(vector_index): the early returns below (RollManifest, the manifest append) never
  // release the manifest. Later AcquireManifest() calls only return because CompactionTask::Run
  // records the failure, which fails the whole VectorLSM.
  RETURN_NOT_OK(AcquireManifest());
  TEST_SYNC_POINT("VectorLSM::DoCompact:ManifestAcquired");
  // Prepare manifest file update taking into account specified policy.
  VectorLSMUpdatePB update;
  for (const auto& chunk : merged_chunks) {
    chunk->AddToUpdate(update);
  }
  // Otherwise the record of a compacted chunk without a file would stay, and a reopen would apply
  // its frontiers again.
  const bool full_update =
      context.GetManifestUpdateType() == ManifestUpdateType::kFull || scope.HasChunkWithoutFile();
  if (!full_update) {
    scope.AddToUpdate(update);
  }

  WritableFile* manifest_file = nullptr;
  {
    std::lock_guard lock(mutex_);
    if (full_update) {
      AddManifestChunksToReset(immutable_chunks_, scope.MakeChunkMatcher(), update);
    }

    // Update manifest file in accordance with the policy.
    manifest_file = manifest_file_.get();
    if (!manifest_file || context.ForceManifestRoll()) {
      manifest_file = VERIFY_RESULT(RollManifest());
      VLOG_WITH_PREFIX_AND_FUNC(1) << "new manifest " << manifest_file->filename();
    }
  }

  VLOG_WITH_PREFIX_AND_FUNC(3) << update.ShortDebugString();
  TEST_SYNC_POINT("VectorLSM::DoCompact:BeforeManifestUpdate");
  // Not after the append: it can fail after writing the record, which a reopen still loads, and a
  // manifest chunk without its file fails the load. Leaking the files is the lesser harm.
  delete_merged_files.Cancel();
  RETURN_NOT_OK(VectorLSMMetadataAppendUpdate(*env_, *manifest_file, update));

  // Update in-memory structure.
  ImmutableChunkPtr writing_chunk;
  {
    std::lock_guard lock(mutex_);
    num_manifest_updates_ = full_update ? 1 : num_manifest_updates_ + 1;
    for (auto& chunk : merged_chunks) {
      chunk->state = ImmutableChunkState::kInManifest;
    }

    // A parallel compaction may shift chunk positions, so match the compacted chunks by identity.
    auto is_compacted = scope.MakeChunkMatcher();
    auto num_erased = std::erase_if(immutable_chunks_, std::ref(is_compacted));
    RSTATUS_DCHECK_EQ(
        num_erased, scope.size(), RuntimeError,
        "Compacted chunk is missing in immutable chunks");

    // Merged chunks carry their inputs' order_no, defining the insertion position.
    auto insert_pos = std::ranges::lower_bound(
        immutable_chunks_, merged_chunks.front()->order_no, {}, &ImmutableChunk::order_no);
    immutable_chunks_.insert(insert_pos, merged_chunks.begin(), merged_chunks.end());
    writing_chunk = OnDiskChunkToManifest();
    // Otherwise the manifest is released by UpdateManifest.
    if (!writing_chunk) {
      ReleaseManifestUnlocked();
    }
  }

  if (writing_chunk) {
    RETURN_NOT_OK(UpdateManifest(
        *manifest_file, std::move(writing_chunk), /* schedule_compaction = */ false));
  }
  TEST_SYNC_POINT_CALLBACK(
      "VectorLSM::DoCompact:ChunksUpdated", const_cast<CompactionType*>(&context.type));

  // Mark input chunks as obsolete. Their files are removed by obsolete_files_remover_.
  scope.Compacted();

  if (metrics_) {
    metrics_->compact_read_bytes->IncrementBy(compact_read_bytes);
    metrics_->compact_write_bytes->IncrementBy(compact_write_bytes);
    metrics_->compact_us->Increment((MonoTime::Now() - compact_start).ToMicroseconds());
  }

  LOG_WITH_PREFIX(INFO) << "Vector index compaction done";
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<std::unique_ptr<typename VectorLSM<Vector, DistanceResult>::CompactionTask>>
VectorLSM<Vector, DistanceResult>::RegisterManualCompaction(StdStatusCallback callback) {
  DCHECK(callback) << "Compaction callback must be specified";

  TEST_SYNC_POINT("VectorLSM::RegisterManualCompaction:Start");

  // TODO(vector_index): do we need to trigger sync flush?
  // TODO(vector_index): do we need to wait for updates_queue_ is empty to grab more chunk
  // for a manual compaction, even without explicit flush being triggered here?
  auto task = std::make_unique<CompactionTask>(*this, CompactionType::kManual, std::move(callback));

  // Check running compactions, only one task for manual compaction is allowed at a time.
  UniqueLock lock(compaction_tasks_mutex_);

  // Bail out if shutdown has already started: CompleteShutdown() must not race a manual
  // compaction registration that would otherwise outlive the VectorLSM.
  RETURN_NOT_OK(RUNNING_STATUS());
  if (has_pending_manual_compaction_ ||
      ContainsTask(compaction_tasks_, CompactionType::kManual)) {
    return STATUS(ServiceUnavailable, "Vector index manual compaction already in progress");
  }
  has_pending_manual_compaction_ = true; // Prevents adding background compaction tasks.
  auto se = ScopeExit([this, &lock]() NO_THREAD_SAFETY_ANALYSIS {
    // Release the pending state and notify shutdown, which may be waiting for it to clear.
    has_pending_manual_compaction_ = false;
    lock.unlock();
    compaction_tasks_cv_.notify_all();
  });

  // Let's wait for ongoing background compactions completion to be able to pick all the
  // chunks for the manual compaction. No other tasks are expected in compaction_tasks_.
  if (!compaction_tasks_.empty()) {
    WaitForCompactionTasksDone(lock);
  }

  TEST_SYNC_POINT("VectorLSM::RegisterManualCompaction:BeforeRegister");

  // Shutdown may have started while picking chunks (lock was released above). RegisterUnlocked
  // refuses to register on a shutting-down VectorLSM and hands the task back to be abandoned, so
  // it cannot outlive the object. CompleteShutdown() waits for has_pending_manual_compaction_ to
  // clear, so it cannot have completed before this point.
  RETURN_NOT_OK(RegisterUnlocked(*task));
  return task;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Result<typename VectorLSM<Vector, DistanceResult>::CompactionTaskPtr>
VectorLSM<Vector, DistanceResult>::CreateBackgroundCompactionTask(CompactionTask* finished_task) {
  std::lock_guard lock(compaction_tasks_mutex_);

  // Retire the finished task and register its successor atomically, so the finished task is not
  // counted as a running background compaction while shutdown is waiting for it to complete.
  if (finished_task) {
    RemoveTaskUnlocked(*finished_task);
  }
  // Unless parallel compactions are allowed, at most one compaction task may run per VectorLSM.
  // A pending manual compaction always blocks new background tasks to avoid starving its
  // registration. Deferred work is not lost: task completion schedules a successor.
  if (has_pending_manual_compaction_ ||
      (!FLAGS_vector_index_allow_parallel_compactions && !compaction_tasks_.empty())) {
    VLOG_WITH_PREFIX(2) << "Skipping background compaction due to another compaction is running";
    return CompactionTaskPtr();
  }

  // TODO(vector_index): None of approaches for picking chunks is checked at this point, which
  // leads to a possibility of unnecessary compaction attempts by creating and submitting
  // a CompactionTask which will do nothing. Alternative way is to try to pick chunks for
  // compaction and in case of success create and submit the task -- but it is better to not
  // setup picked chunks for the compaction task letting it pick large scope on execution.
  auto task = std::make_unique<CompactionTask>(*this);
  VLOG_WITH_PREFIX(2) << "Created background compaction task: " << task->ToString();
  RETURN_NOT_OK(RegisterUnlocked(*task));
  return task;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::ScheduleBackgroundCompaction(
    CompactionTask* finished_task) {
  auto se = ScopeExit([this, &finished_task] {
    if (finished_task) {
      std::lock_guard lock(compaction_tasks_mutex_);
      RemoveTaskUnlocked(*finished_task);
    }
  });

  if (!FLAGS_vector_index_enable_compactions) {
    VLOG_WITH_PREFIX(2) << "Background compactions disabled by gflag";
    return;
  }

  if (!auto_compactions_enabled_) {
    VLOG_WITH_PREFIX(2) << "Background compactions disabled";
    return;
  }

  if (IsShuttingDown()) {
    return;
  }

  // TODO(vector_index): this logic should be replaced with compaction_score calculation with
  // triggering on the following conditions: 1) immutable chunk's state becomes kInManifest, 2)
  // a chunk is being deleted from immutable_chunks_ collection. The following formula should be
  // used: score = [num chunks in manifest] / file_number_compaction_trigger. And the compaction
  // should be triggered if score >= 1.
  size_t num_manifested_chunks_on_disk = 0;
  {
    SharedLock lock(mutex_);

    num_manifested_chunks_on_disk = std::ranges::count_if(
        immutable_chunks_,
        [](auto&& chunk) { return chunk->ReadyForCompaction() && chunk->file; });
  }
  if (num_manifested_chunks_on_disk < FilesNumberCompactionTrigger()) {
    VLOG_WITH_PREFIX(2) << Format(
        "Skipping background compaction due to the number of manifested chunks "
        "on disk ($0) is less than the value of the compaction trigger ($1)",
        num_manifested_chunks_on_disk, FilesNumberCompactionTrigger());
    return;
  }

  // CreateBackgroundCompactionTask retires the finished task itself, so clear it here to stop the
  // scope guard from removing it a second time.
  auto task = CreateBackgroundCompactionTask(std::exchange(finished_task, nullptr));

  // Nothing to submit if shutting down (non-OK) or no background compaction is needed (null task).
  if (!task.ok() || !*task) {
    LOG_IF_WITH_PREFIX(INFO, !task.ok())
        << "Not scheduling background compaction: " << task.status();
    return;
  }

  // TODO(vector_index): figure out what to do with bad status.
  WARN_NOT_OK(SubmitTask(std::move(*task)), "Failed to submit background compaction task");
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::ScheduleManualCompaction(StdStatusCallback callback) {
  LOG_WITH_PREFIX(INFO) << "Vector index manual compaction requested";

  RETURN_NOT_OK(RUNNING_STATUS());

  auto task = VERIFY_RESULT(RegisterManualCompaction(std::move(callback)));
  if (!task) {
    return STATUS(IllegalState, "Failed to register manual compaction");
  }

  return SubmitTask(std::move(task));
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::EnableAutoCompactions() {
  auto_compactions_enabled_ = true;
  LOG_WITH_PREFIX(INFO) << "Background compactions enabled";
  ScheduleBackgroundCompaction(/* finished_task= */ nullptr);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::Compact(bool wait) {
  if (!wait) {
    return ScheduleManualCompaction([this](const auto& status) {
      // TODO(vector_index): think on how to report failed async compactions.
      LOG_IF_WITH_PREFIX(ERROR, !status.ok()) << "Manual compaction failed: " << status;
    });
  }

  std::promise<Status> compaction_done;
  auto scheduled = ScheduleManualCompaction([&compaction_done](const Status& status){
    compaction_done.set_value(status);
  });
  if (!scheduled.ok()) {
    compaction_done.set_value(scheduled);
  }
  return compaction_done.get_future().get();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::WaitForCompaction() {
  // Wait for manual compaction task is completed. Returns immediately if there's no ongoing
  // manual compaction task.
  UniqueLock lock(compaction_tasks_mutex_);
  compaction_tasks_cv_.wait(
      lock,
      [this]() NO_THREAD_SAFETY_ANALYSIS {
        return !ContainsTask(compaction_tasks_, CompactionType::kManual);
      });

  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::RegisterUnlocked(CompactionTask& task) {
  // thread_pool is always set on an opened VectorLSM and cleared in the destructor, so a null value
  // here means a compaction task is being registered on a destroyed VectorLSM.
  DCHECK_ONLY_NOTNULL(options_.thread_pool);

  // Do not register a task once shutdown has started -- it could outlive the VectorLSM. Callers
  // hold compaction_tasks_mutex_, which CompleteShutdown() also takes, so the state observed here
  // is consistent with the shutdown wait, and the caller gets the task back to abandon it.
  RETURN_NOT_OK(RUNNING_STATUS());

  // Sanity check.
  DCHECK(!compaction_tasks_.contains(&task));

  compaction_tasks_.insert(&task);
  compaction_tasks_cv_.notify_all();
  return Status::OK();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::Deregister(CompactionTask& task) {
  std::lock_guard lock(compaction_tasks_mutex_);
  RemoveTaskUnlocked(task);
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
void VectorLSM<Vector, DistanceResult>::RemoveTaskUnlocked(CompactionTask& task) {
  // Sanity check.
  DCHECK(compaction_tasks_.contains(&task));

  compaction_tasks_.erase(&task);
  compaction_tasks_cv_.notify_all();
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
Status VectorLSM<Vector, DistanceResult>::SubmitTask(CompactionTaskPtr task) {
  // TODO(vector_index): specify disk_group_no during submitting.
  auto submitted = options_.compaction_token->Submit(&task);
  if (!submitted.ok()) {
    LOG_WITH_PREFIX(ERROR) << "Failed to submit task " << task->ToString()
                           << ", status: " << submitted;
    Deregister(*task);
  }

  return submitted;
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
template<typename Lock>
void VectorLSM<Vector, DistanceResult>::WaitForCompactionTasksDone(
    Lock& lock, bool wait_for_no_pending_manual) {
  DCHECK_EQ(lock.mutex(), &compaction_tasks_mutex_);
  compaction_tasks_cv_.wait(
      lock, [this, wait_for_no_pending_manual]() NO_THREAD_SAFETY_ANALYSIS {
        return compaction_tasks_.empty() &&
               (!wait_for_no_pending_manual || !has_pending_manual_compaction_);
      });
}

YB_INSTANTIATE_TEMPLATE_FOR_ALL_VECTOR_AND_DISTANCE_RESULT_TYPES(VectorLSM);

template void MergeChunkResults<float>(
    std::vector<VectorWithDistance<float>>& combined_results,
    std::vector<VectorWithDistance<float>>& chunk_results,
    size_t max_num_results);

size_t TEST_GetCompactionChunkMaxMemStoreBytes(size_t block_cache_capacity) {
  return GetCompactionChunkMaxMemStoreBytes(block_cache_capacity).bytes;
}

}  // namespace yb::vector_index
