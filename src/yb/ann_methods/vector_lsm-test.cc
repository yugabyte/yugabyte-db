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

#include <atomic>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

#include <google/protobuf/any.pb.h>

#include "yb/ann_methods/hnswlib_wrapper.h"
#include "yb/ann_methods/vector_lsm-test.pb.h"

#include "yb/hnsw/vector_index_test_base.h"

#include "yb/rocksdb/metadata.h"

#include "yb/rpc/thread_pool.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/path_util.h"
#include "yb/util/priority_thread_pool.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/sync_point.h"
#include "yb/util/tcmalloc_util.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/vector_index/vector_lsm.h"
#include "yb/vector_index/vector_lsm_metadata.h"
#include "yb/vector_index/vector_payload_map.h"
#include "yb/vector_index/vectorann_util.h"

using namespace std::literals;
using namespace yb::size_literals;

DECLARE_bool(TEST_enable_sync_points);
DECLARE_bool(TEST_vector_index_exact);
DECLARE_bool(TEST_vector_index_insert_out_of_memory);
DECLARE_bool(TEST_vector_index_skip_manifest_update_during_shutdown);
DECLARE_bool(vector_index_enable_compactions);
DECLARE_int32(vector_index_files_number_compaction_trigger);
DECLARE_int32(vector_index_compaction_size_amp_max_percent);
DECLARE_int32(vector_index_compaction_size_ratio_percent);
DECLARE_int32(vector_index_compaction_size_ratio_min_merge_width);
DECLARE_uint32(vector_index_compaction_size_ratio_max_merge_width);
DECLARE_uint64(TEST_vector_index_delay_saving_first_chunk_ms);
DECLARE_uint64(vector_index_compaction_always_include_size_threshold);
DECLARE_uint64(vector_index_compaction_chunk_max_memstore_size_mb);
DECLARE_uint32(vector_index_compaction_chunk_max_memstore_size_percentage);
DECLARE_uint32(vector_index_num_compactions_limit);
DECLARE_uint64(vector_index_initial_chunk_memstore_size_mb);
DECLARE_uint64(vector_index_initial_chunk_size);
DECLARE_uint64(vector_index_max_manifest_updates);
DECLARE_uint64(vector_index_max_merge_tasks);
DECLARE_uint64(vector_index_task_size);

METRIC_DEFINE_entity(table);

namespace yb::vector_index {

extern MonoDelta TEST_sleep_on_merged_chunk_populated;

}

namespace yb::ann_methods {

YB_STRONGLY_TYPED_BOOL(NormalizeVectors);
YB_STRONGLY_TYPED_BOOL(InSavingChunk);

namespace {

using ParamType = vector_index::StoreVectorPayload;

vector_index::StoreVectorPayload StorePayload(const ParamType& param) {
  return param;
}

std::string ParamToString(const testing::TestParamInfo<ParamType>& param_info) {
  return "kYbHnswHnswlib"s + (StorePayload(param_info.param) ? "WithPayload" : "");
}

// Loads the manifest from disk, replays add/remove updates, and returns alive chunks sorted by
// order_no. A chunk is alive if it was added and not subsequently removed in the manifest.
Result<std::vector<vector_index::VectorLSMChunkPB>> LoadAliveManifestChunks(
    Env* env, const std::string& storage_dir) {
  auto load_result = VERIFY_RESULT(vector_index::VectorLSMMetadataLoad(env, storage_dir));
  auto& chunks = load_result.chunks;
  std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.order_no() < rhs.order_no();
  });
  return std::move(chunks);
}

Result<size_t> NumChunks(const std::string& storage_dir) {
  return VERIFY_RESULT(LoadAliveManifestChunks(Env::Default(), storage_dir)).size();
}

// The number of chunks with VectorLSMChunkPB::vectors_normalized.
Result<size_t> NumNormalizedChunks(const std::string& storage_dir) {
  size_t result = 0;
  for (const auto& chunk : VERIFY_RESULT(LoadAliveManifestChunks(Env::Default(), storage_dir))) {
    result += chunk.vectors_normalized();
  }
  return result;
}

} // namespace

using vector_index::TEST_GetCompactionChunkMaxMemStoreBytes;
using vector_index::VectorId;

using FloatVectorLSM = vector_index::VectorLSM<std::vector<float>, float>;
using InsertEntries = typename FloatVectorLSM::InsertEntries;
using MergeFilter = vector_index::VectorLSMMergeFilter;
using MergeFilterPtr = vector_index::VectorLSMMergeFilterPtr;


class SimpleVectorLSMKeyValueStorage {
 public:
  SimpleVectorLSMKeyValueStorage() = default;

  void StoreVector(const VectorId& vector_id, size_t index) {
    storage_.emplace(vector_id, index);
  }

  size_t GetVectorIndex(VectorId vector_id) {
    auto it = storage_.find(vector_id);
    CHECK(it != storage_.end());
    return it->second;
  }

 private:
  std::unordered_map<VectorId, size_t> storage_;
};

class TestFrontier : public storage::UserFrontier {
 public:
  std::unique_ptr<UserFrontier> Clone() const override {
    return std::make_unique<TestFrontier>(*this);
  }

  std::string ToString() const override {
    return YB_CLASS_TO_STRING(vertex_id, history_cutoff);
  }

  void ToPB(google::protobuf::Any* any) const override {
    vector_index::VectorLSMTestFrontierPB pb;
    pb.set_vertex_id(vertex_id_.data(), vertex_id_.size());
    pb.set_history_cutoff(history_cutoff_.ToPB());
    any->PackFrom(pb);
  }

  bool Equals(const UserFrontier& pre_rhs) const override {
    const auto& lhs = *this;
    const auto& rhs = down_cast<const TestFrontier&>(pre_rhs);
    return YB_CLASS_EQUALS(vertex_id, history_cutoff);
  }

  void Update(const UserFrontier& pre_rhs, storage::UpdateUserValueType update_type) override {
    const auto& rhs = down_cast<const TestFrontier&>(pre_rhs);
    switch (update_type) {
      case storage::UpdateUserValueType::kLargest:
        vertex_id_ = std::max(vertex_id_, rhs.vertex_id_);
        history_cutoff_.MakeAtLeast(rhs.history_cutoff_);
        update_log_ += rhs.update_log_;
        return;
      case storage::UpdateUserValueType::kSmallest:
        vertex_id_ = std::min(vertex_id_, rhs.vertex_id_);
        history_cutoff_.MakeAtMost(rhs.history_cutoff_);
        return;
    }
    FATAL_INVALID_ENUM_VALUE(storage::UpdateUserValueType, update_type);
  }

  bool IsUpdateValid(const UserFrontier& rhs, storage::UpdateUserValueType type) const override {
    return true;
  }

  Slice FilterAsSlice() override {
    return Slice();
  }

  void ResetFilter() override {
  }

  void FromOpIdPBDeprecated(const OpIdPB& op_id) override {
  }

  Status FromPB(const google::protobuf::Any& any) override {
    vector_index::VectorLSMTestFrontierPB pb;
    if (!any.UnpackTo(&pb)) {
      return STATUS_FORMAT(Corruption, "Unpack test frontier failed");
    }

    vertex_id_ = VERIFY_RESULT(vector_index::FullyDecodeVectorId(pb.vertex_id()));
    history_cutoff_ = HybridTime::FromPB(pb.history_cutoff());
    return Status::OK();
  }

  uint64_t GetHybridTimeAsUInt64() const override {
    return 0;
  }

  VectorId vertex_id() const {
    return vertex_id_;
  }

  void SetVertexId(VectorId vertex_id) {
    vertex_id_ = vertex_id;
  }

  HybridTime history_cutoff() const {
    return history_cutoff_;
  }

  void SetHistoryCutoff(HybridTime history_cutoff) {
    history_cutoff_ = history_cutoff;
  }

  const std::string& update_log() const {
    return update_log_;
  }

  void SetUpdateLog(std::string update_log) {
    update_log_ = std::move(update_log);
  }

 private:
  VectorId vertex_id_;
  HybridTime history_cutoff_;
  // Appended to by every largest update, so it shows the order and the count of updates.
  // Not persisted.
  std::string update_log_;
};

class TestFrontiers : public storage::UserFrontiersBase<TestFrontier> {
 public:
  TestFrontiers() = default;

  explicit TestFrontiers(const InsertEntries& entries) {
    Smallest().SetVertexId(entries.front().vector_id);
    Largest().SetVertexId(entries.front().vector_id);
  }
};

class VectorLSMTestBase : public hnsw::VectorIndexTestBase {
 protected:
  constexpr static size_t kDefaultChunkSize = 64;

  explicit VectorLSMTestBase(ParamType backend_param)
      : thread_pool_(rpc::ThreadPoolOptions {
          .name = "Insert Thread Pool",
          .max_workers = 10,
        }),
        priority_thread_pool_(/* max_running_tasks = */ 2),
        backend_param_(backend_param) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = true;
  }

  ParamType backend_param() const { return backend_param_; }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
    // Mutable chunks are sized by the vector count each test opens its LSM with.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_initial_chunk_memstore_size_mb) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = 1;
    hnsw::VectorIndexTestBase::SetUp();
  }

  Status InitVectorLSM(FloatVectorLSM& lsm, size_t dimensions, size_t vectors_per_chunk);

  Status OpenVectorLSM(
      FloatVectorLSM& lsm, size_t dimensions, size_t vectors_per_chunk,
      vector_index::DistanceKind distance_kind = vector_index::DistanceKind::kL2Squared,
      const MemTrackerPtr& mem_tracker = {},
      const std::string& storage_dir = {});

  Status InsertCube(
      FloatVectorLSM& lsm, size_t dimensions,
      size_t block_size = std::numeric_limits<size_t>::max(),
      size_t min_entry_idx = 0);

  // Inserts inserted_entries_[begin, end) in blocks of block_size.
  Status InsertEntryRange(FloatVectorLSM& lsm, size_t begin, size_t end, size_t block_size);

  Status InsertRandom(
      FloatVectorLSM& lsm, size_t dimensions, size_t num_entries,
      size_t block_size = std::numeric_limits<size_t>::max());

  Status InsertRandomAndFlush(
      FloatVectorLSM& lsm, size_t dimensions, size_t num_entries,
      size_t block_size = std::numeric_limits<size_t>::max());

  Status WaitForBackgroundInsertsDone(
      const FloatVectorLSM& lsm, MonoDelta timeout = MonoDelta::FromSeconds(60));

  Status WaitForCompactionsDone(
      const FloatVectorLSM& lsm, MonoDelta timeout = MonoDelta::FromSeconds(60));

  void VerifyVectorLSM(FloatVectorLSM& lsm, size_t dimensions, float distance_tolerance = 0);

  void CheckQueryVector(
      FloatVectorLSM& lsm, const FloatVectorLSM::Vector& query_vector, size_t max_num_results,
      float distance_tolerance = 0);

  Result<std::vector<std::string>> GetFiles(FloatVectorLSM& lsm);

  // Obsolete chunk files can be deleted in background after a compaction has returned.
  Status WaitForFiles(FloatVectorLSM& lsm, const std::string& expected);

  vector_index::StoreVectorPayload store_vector_payload() const {
    return StorePayload(backend_param());
  }

  void TestFlushRetirement(bool fail);
  void TestOutOfOrderFlush(bool fail);

  void TestBootstrap(bool flush);

  void TestBackgroundCompactionSizeRatio(bool test_metrics);

  void TestMultipleChunksSimpleCompaction(vector_index::DistanceKind distance_kind);

  // Saves num_chunks chunks and damages their blocks while the LSM is closed, so they are read
  // from disk. Returns the storage directory.
  Result<std::string> SaveDamagedChunks(size_t dimensions, size_t num_chunks);

  void TestDamagedChunk(bool use_merge_tasks);

  MergeFilterPtr GetMergeFilter();

  void SetMergeFilter(MergeFilterPtr&& filter);

  void SetMergeFilter(storage::FilterDecision decision) {
    SetMergeFilter(CreateDummyMergeFilter(decision));
  }

  struct ChunkedCompactionHelper {
   private:
    VectorLSMTestBase& test;

   public:
    std::string storage_dir;
    size_t max_vectors_per_compaction_chunk = 0;
    size_t vectors_per_input_chunk = 0;
    size_t total_vectors = 0;
    size_t expected_output_chunks = 0;

    explicit ChunkedCompactionHelper(VectorLSMTestBase& test);

    Status Run(size_t num_dimensions, size_t num_input_chunks, size_t mem_store_limit_mb);

    Status RunWithBlockCachePercentage(
        size_t num_dimensions, size_t num_input_chunks, uint32_t block_cache_percentage);

   private:
    static auto ScopedCompactionFlags(
        bool enable_compactions, size_t mem_store_limit_mb, uint32_t block_cache_percentage);

    Status RunInternal(
        size_t num_dimensions, size_t num_input_chunks, size_t mem_store_limit_bytes);
  };

  template <typename FilterImpl>
  struct FilterProxy : public MergeFilter {
    FilterImpl filter;
    explicit FilterProxy(FilterImpl&& impl) : filter(std::move(impl)) {}
    storage::FilterDecision Filter(VectorId vector_id, Slice payload) override {
      return filter(vector_id, payload);
    }
  };

  static MergeFilterPtr CreateDummyMergeFilter(storage::FilterDecision decision) {
    auto filter = [decision](VectorId vector_id, Slice payload) {
      VLOG(1) << "DummyMergeFilter: " << vector_id << " => " << decision;
      return decision;
    };
    return std::make_unique<FilterProxy<decltype(filter)>>(std::move(filter));
  }

  rpc::ThreadPool thread_pool_;
  PriorityThreadPool priority_thread_pool_;
  ParamType backend_param_;
  SimpleVectorLSMKeyValueStorage key_value_storage_;
  InsertEntries inserted_entries_;
  simple_spinlock merge_filter_mutex_;
  MergeFilterPtr merge_filter_;
  // Passed to the indexes opened by OpenVectorLSM.
  vector_index::VectorTenantExtractor tenant_extractor_;
  // See VectorLSMOptions::deletions_cutoff, of the storages opened by OpenVectorLSM.
  std::atomic<HybridTime> deletions_cutoff_{HybridTime::kMin};
  // Passed by OpenVectorLSM as VectorLSMOptions::normalize_vectors, with the inner product traits
  // as DocDB does for cosine. Without a value, the LSM gets no such traits, like an older binary.
  std::optional<NormalizeVectors> normalize_vectors_;
  // See VectorLSMOptions::write_time_extractor, of the storages opened by OpenVectorLSM.
  vector_index::VectorWriteTimeExtractor write_time_extractor_;

  MetricEntityPtr vector_index_metric_entity_ =
      METRIC_ENTITY_table.Instantiate(metric_registry_.get(), "test_table");
};

class VectorLSMTest : public VectorLSMTestBase,
                      public testing::WithParamInterface<ParamType> {
 public:
  VectorLSMTest() : VectorLSMTestBase(GetParam()) {}
};

// Backend-independent VectorLSM tests (insert registry, flush barrier) without payloads.
class VectorLSMHnswlibTest : public VectorLSMTestBase {
 public:
  VectorLSMHnswlibTest() : VectorLSMTestBase(vector_index::StoreVectorPayload::kFalse) {}

 protected:
  void TestCompactionCutoffBelowUnsavedDeletions(InSavingChunk in_saving_chunk);
};

constexpr static size_t GetNumEntriesByDimensions(size_t dimensions) {
  return 1ULL << dimensions;
}

static size_t GetNumDimensionsByEntries(size_t num_entries) {
  return std::ceil(std::log2(num_entries));
}

std::string PayloadForVector(const VectorId& vector_id) {
  return "value_" + vector_id.ToString();
}

FloatVectorLSM::InsertEntries CubeInsertEntries(
    size_t dimensions, vector_index::StoreVectorPayload store_payload) {
  FloatVectorLSM::InsertEntries result;
  for (size_t i = 1; i <= GetNumEntriesByDimensions(dimensions); ++i) {
    auto bits = i - 1;
    FloatVector vector(dimensions);
    for (size_t d = 0; d != dimensions; ++d) {
      vector[d] = 1.f * ((bits >> d) & 1);
    }
    auto vector_id = VectorId::GenerateRandom();
    result.emplace_back(FloatVectorLSM::InsertEntry {
      .vector_id = vector_id,
      .vector = std::move(vector),
      .payload = store_payload ? ValueBuffer(PayloadForVector(vector_id)) : ValueBuffer(),
    });
  }
  return result;
}

FloatVectorLSM::InsertEntries RandomEntries(
    size_t dimensions, size_t num_entries, vector_index::StoreVectorPayload store_payload) {
  static std::uniform_real_distribution<> distribution;

  FloatVectorLSM::InsertEntries result;
  while (num_entries-- > 0) {
    auto vector_id = VectorId::GenerateRandom();
    result.emplace_back(FloatVectorLSM::InsertEntry {
      .vector_id = vector_id,
      .vector = RandomFloatVector(dimensions, distribution),
      .payload = store_payload ? ValueBuffer(PayloadForVector(vector_id)) : ValueBuffer(),
    });
  }
  return result;
}

vector_index::VectorLSMDeletion Deletion(const VectorId& vector_id, HybridTime hybrid_time) {
  return vector_index::VectorLSMDeletion {
    .vector_id = vector_id,
    .hybrid_time = hybrid_time,
  };
}

vector_index::VectorLSMDeletionList RandomDeletions(size_t num_deletions) {
  vector_index::VectorLSMDeletionList result;
  result.reserve(num_deletions);
  for (size_t i = 0; i != num_deletions; ++i) {
    result.push_back(Deletion(VectorId::GenerateRandom(), HybridTime(10 + i)));
  }
  return result;
}

auto GenerateVectorIds(size_t num) {
  std::vector<VectorId> result;
  result.reserve(num);
  while (result.size() < num) {
    result.emplace_back(VectorId::GenerateRandom());
  }
  return result;
}

Status VectorLSMTestBase::InsertCube(
    FloatVectorLSM& lsm, size_t dimensions, size_t block_size,
    size_t min_entry_idx) {
  inserted_entries_ = CubeInsertEntries(dimensions, store_vector_payload());
  size_t num_inserts = 0;
  for (size_t i = 0; i < inserted_entries_.size(); i += block_size) {
    auto begin = inserted_entries_.begin() + i;
    auto end = inserted_entries_.begin() + std::min(i + block_size, inserted_entries_.size());
    if (i < min_entry_idx) {
      ptrdiff_t delta = min_entry_idx - i;
      if (delta >= end - begin) {
        continue;
      }
      begin += delta;
    }
    FloatVectorLSM::InsertEntries block_entries(begin, end);
    TestFrontiers frontiers(block_entries);
    for (; begin != end; ++begin) {
      key_value_storage_.StoreVector(
          begin->vector_id, begin - inserted_entries_.begin() + 1);
    }
    RETURN_NOT_OK(lsm.Insert(block_entries, { .frontiers = &frontiers }));
    ++num_inserts;
  }
  LOG(INFO) << "Inserted " << inserted_entries_.size() << " entries "
            << "via " << num_inserts << " batches";
  return Status::OK();
}

Status VectorLSMTestBase::InsertEntryRange(
    FloatVectorLSM& lsm, size_t begin, size_t end, size_t block_size) {
  for (auto i = begin; i < end; i += block_size) {
    FloatVectorLSM::InsertEntries block_entries(
        inserted_entries_.begin() + i, inserted_entries_.begin() + std::min(i + block_size, end));
    TestFrontiers frontiers(block_entries);
    for (size_t j = 0; j != block_entries.size(); ++j) {
      key_value_storage_.StoreVector(block_entries[j].vector_id, i + j + 1);
    }
    RETURN_NOT_OK(lsm.Insert(block_entries, { .frontiers = &frontiers }));
  }
  return Status::OK();
}

Status VectorLSMTestBase::InsertRandom(
    FloatVectorLSM& lsm, size_t dimensions, size_t num_entries, size_t batch_size) {
  inserted_entries_ = RandomEntries(dimensions, num_entries, store_vector_payload());
  size_t num_inserts = 0;
  for (size_t i = 0; i < inserted_entries_.size(); i += batch_size) {
    auto begin = inserted_entries_.begin() + i;
    auto end = inserted_entries_.begin() + std::min(i + batch_size, inserted_entries_.size());
    FloatVectorLSM::InsertEntries block_entries(begin, end);
    TestFrontiers frontiers(block_entries);
    for (; begin != end; ++begin) {
      key_value_storage_.StoreVector(
          begin->vector_id, begin - inserted_entries_.begin() + 1);
    }
    RETURN_NOT_OK(lsm.Insert(block_entries, { .frontiers = &frontiers }));
    ++num_inserts;
  }
  LOG(INFO) << "Inserted " << inserted_entries_.size() << " entries "
            << "via " << num_inserts << " batches";
  return Status::OK();
}

Status VectorLSMTestBase::InsertRandomAndFlush(
    FloatVectorLSM& lsm, size_t dimensions, size_t num_entries, size_t batch_size) {
  RETURN_NOT_OK(InsertRandom(lsm, dimensions, num_entries, batch_size));
  RETURN_NOT_OK(WaitForBackgroundInsertsDone(lsm));
  return lsm.Flush(/* wait = */ true);
}

Status VectorLSMTestBase::WaitForBackgroundInsertsDone(
    const FloatVectorLSM& lsm, MonoDelta timeout) {
  return LoggedWaitFor(
      [&lsm] { return !lsm.TEST_HasBackgroundInserts(); }, timeout * kTimeMultiplier,
      "Background inserts done", MonoDelta::FromMilliseconds(100), /* delay_multiplier = */ 1.0);
}

Status VectorLSMTestBase::WaitForCompactionsDone(const FloatVectorLSM& lsm, MonoDelta timeout) {
  return LoggedWaitFor(
      [&lsm] { return !lsm.TEST_HasCompactions(); }, timeout * kTimeMultiplier,
      "Compactions done", MonoDelta::FromMilliseconds(100), /* delay_multiplier = */ 1.0);
}

Status VectorLSMTestBase::OpenVectorLSM(
    FloatVectorLSM& lsm, size_t dimensions, size_t vectors_per_chunk,
    vector_index::DistanceKind distance_kind, const MemTrackerPtr& mem_tracker,
    const std::string& storage_dir) {

  std::string dir = storage_dir;
  if (dir.empty()) {
    std::string test_dir;
    RETURN_NOT_OK(Env::Default()->GetTestDirectory(&test_dir));
    dir = JoinPathSegments(
        test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_initial_chunk_size) = vectors_per_chunk;

  vector_index::HNSWOptions hnsw_options = {
    .dimensions = dimensions,
    .distance_kind = distance_kind,
  };
  FloatVectorLSM::VectorIndexTraits normalized_traits;
  if (normalize_vectors_) {
    SCHECK_EQ(distance_kind, vector_index::DistanceKind::kCosine, InvalidArgument, "Not cosine");
    auto normalized_options = hnsw_options;
    normalized_options.distance_kind = vector_index::DistanceKind::kInnerProduct;
    normalized_traits = VERIFY_RESULT((CreateHnswlibIndexTraits<std::vector<float>, float>(
        block_cache_, normalized_options, mem_tracker, tenant_extractor_)));
  }
  FloatVectorLSM::Options options = {
    .log_prefix = "Test: ",
    .storage_dir = dir,
    .vector_index_traits = VERIFY_RESULT((CreateHnswlibIndexTraits<std::vector<float>, float>(
        block_cache_, hnsw_options, mem_tracker, tenant_extractor_))),
    .thread_pool = &thread_pool_,
    .insert_thread_pool = &thread_pool_,
    .compaction_token = std::make_shared<PriorityThreadPoolToken>(priority_thread_pool_),
    .frontiers_factory = [] { return std::make_unique<TestFrontiers>(); },
    .wait_frontier_durable = {},
    .vector_merge_filter_factory = [this] { return GetMergeFilter(); },
    .deletions_cutoff = [this]() -> Result<HybridTime> { return deletions_cutoff_.load(); },
    .compaction_frontier = [](HybridTime history_cutoff) -> storage::UserFrontierPtr {
      auto result = std::make_unique<TestFrontier>();
      result->SetHistoryCutoff(history_cutoff);
      return result;
    },
    .drop_non_idempotent_frontiers = [](storage::UserFrontiers& frontiers) {
      down_cast<TestFrontier&>(frontiers.Largest()).SetUpdateLog("");
    },
    .write_time_extractor = write_time_extractor_,
    .file_extension = "",
    .metric_entity = vector_index_metric_entity_,
    .block_cache_capacity = block_cache_->capacity(),
    .store_vector_payload = store_vector_payload(),
    .normalized_vector_index_traits = std::move(normalized_traits),
    .normalize_vectors = normalize_vectors_.value_or(NormalizeVectors::kFalse).get(),
  };
  auto status = lsm.Open(std::move(options));
  if (status.ok()) {
    lsm.EnableAutoCompactions();
  }
  return status;
}

VectorLSMTestBase::ChunkedCompactionHelper::ChunkedCompactionHelper(VectorLSMTestBase& test)
    : test(test) {}

auto VectorLSMTestBase::ChunkedCompactionHelper::ScopedCompactionFlags(
    bool enable_compactions, size_t mem_store_limit_mb, uint32_t block_cache_percentage) {
  const bool old_enable_compactions = FLAGS_vector_index_enable_compactions;
  const uint64_t old_chunk_max_memstore_size_mb =
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb;
  const uint32_t old_chunk_max_memstore_size_percentage =
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = enable_compactions;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = mem_store_limit_mb;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = block_cache_percentage;

  return ScopeExit([old_enable_compactions, old_chunk_max_memstore_size_mb,
                    old_chunk_max_memstore_size_percentage] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = old_enable_compactions;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) =
        old_chunk_max_memstore_size_mb;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) =
        old_chunk_max_memstore_size_percentage;
  });
}

Status VectorLSMTestBase::ChunkedCompactionHelper::Run(
    size_t num_dimensions, size_t num_input_chunks, size_t mem_store_limit_mb) {
  auto flags_scope = ChunkedCompactionHelper::ScopedCompactionFlags(
      /* enable_compactions = */ false, mem_store_limit_mb, /* block_cache_percentage = */ 0);
  return RunInternal(num_dimensions, num_input_chunks, mem_store_limit_mb * 1_MB);
}

Status VectorLSMTestBase::ChunkedCompactionHelper::RunWithBlockCachePercentage(
    size_t num_dimensions, size_t num_input_chunks, uint32_t block_cache_percentage) {
  auto flags_scope = ChunkedCompactionHelper::ScopedCompactionFlags(
      /* enable_compactions = */ false, /* mem_store_limit_mb = */ 0, block_cache_percentage);
  const size_t mem_store_limit_bytes = TEST_GetCompactionChunkMaxMemStoreBytes(
      test.block_cache_->capacity());
  SCHECK_GT(mem_store_limit_bytes, 0, InvalidArgument, "percentage-based limit must be positive");
  return RunInternal(num_dimensions, num_input_chunks, mem_store_limit_bytes);
}

Status VectorLSMTestBase::ChunkedCompactionHelper::RunInternal(
    size_t num_dimensions, size_t num_input_chunks, size_t mem_store_limit_bytes) {
  FloatVectorLSM lsm;
  RETURN_NOT_OK(test.OpenVectorLSM(lsm, num_dimensions, kDefaultChunkSize));

  storage_dir = lsm.StorageDir();
  max_vectors_per_compaction_chunk = lsm.EstimateNumVectorsForBytes(mem_store_limit_bytes);
  SCHECK_GT(
      max_vectors_per_compaction_chunk, 0, InvalidArgument,
      "max_vectors_per_compaction_chunk must be positive");

  // Each input chunk is slightly larger than one compaction output chunk (by at least 25%) so
  // compaction must split inputs and produce multiple outputs spanning input boundaries.
  vectors_per_input_chunk =
      max_vectors_per_compaction_chunk + std::max<size_t>(max_vectors_per_compaction_chunk / 4, 1);

  for (size_t i = 0; i < num_input_chunks; ++i) {
    RETURN_NOT_OK(test.InsertRandomAndFlush(lsm, num_dimensions, vectors_per_input_chunk));
  }
  SCHECK_EQ(num_input_chunks, lsm.NumImmutableChunks(), IllegalState, "input chunk count");

  RETURN_NOT_OK(lsm.Compact(/* wait = */ true));

  total_vectors = vectors_per_input_chunk * num_input_chunks;
  expected_output_chunks = ceil_div(total_vectors, max_vectors_per_compaction_chunk);
  SCHECK_EQ(
      expected_output_chunks, lsm.NumImmutableChunks(), IllegalState, "output chunk count");

  return Status::OK();
}

Status VectorLSMTestBase::InitVectorLSM(
    FloatVectorLSM& lsm, size_t dimensions, size_t vectors_per_chunk) {
  RETURN_NOT_OK(OpenVectorLSM(lsm, dimensions, vectors_per_chunk));
  return InsertCube(lsm, dimensions, vectors_per_chunk);
}

void VectorLSMTestBase::VerifyVectorLSM(
    FloatVectorLSM& lsm, size_t dimensions, float distance_tolerance) {
  // Use power-of-2 query vectors to guarantee unique distances for all distance kinds
  // (L2, inner product, cosine). Uniform queries like (0,...,0) are degenerate for cosine,
  // and linear queries like (1,2,3,...) produce ties for cosine (e.g., subsets {0,5} and {1,4}
  // have the same sum). Powers of 2 ensure unique subset sums, preventing ties.
  FloatVectorLSM::Vector query1(dimensions);
  FloatVectorLSM::Vector query2(dimensions);
  for (size_t d = 0; d < dimensions; ++d) {
    query1[d] = static_cast<float>(1 << d);
    query2[d] = static_cast<float>(1 << (dimensions - 1 - d));
  }
  CheckQueryVector(lsm, query1, dimensions + 1, distance_tolerance);
  CheckQueryVector(lsm, query2, dimensions + 1, distance_tolerance);
}

void VectorLSMTestBase::CheckQueryVector(
    FloatVectorLSM& lsm, const FloatVectorLSM::Vector& query_vector, size_t max_num_results,
    float distance_tolerance) {
  bool stop = false;

  FloatVectorLSM::SearchResults expected_results;
  for (const auto& entry : inserted_entries_) {
    expected_results.emplace_back(entry.vector_id, lsm.Distance(query_vector, entry.vector));
  }
  auto less_condition = [](const auto& lhs, const auto& rhs) {
    return lhs.distance == rhs.distance ? lhs.vector_id < rhs.vector_id
                                        : lhs.distance < rhs.distance;
  };
  std::sort(expected_results.begin(), expected_results.end(), less_condition);

  expected_results.resize(std::min(expected_results.size(), max_num_results));

  while (!stop) {
    stop = !lsm.TEST_HasBackgroundInserts();

    vector_index::SearchOptions options = {
      .max_num_results = max_num_results,
      .ef = 0,
    };
    auto search_result = ASSERT_RESULT(lsm.Search(query_vector, options));
    VLOG(1) << "  Search result: " << AsString(search_result);
    VLOG(1) << "Expected result: " << AsString(expected_results);

    ASSERT_EQ(search_result.size(), expected_results.size());

    std::sort(search_result.begin(), search_result.end(), less_condition);

    for (size_t i = 0; i != expected_results.size(); ++i) {
      ASSERT_NEAR(search_result[i].distance, expected_results[i].distance, distance_tolerance);
      ASSERT_EQ(search_result[i].vector_id, expected_results[i].vector_id);
      ASSERT_EQ(
          search_result[i].payload.ToStringBuffer(),
          store_vector_payload() ? PayloadForVector(search_result[i].vector_id) : std::string());
    }
  }
}

Result<std::vector<std::string>> VectorLSMTestBase::GetFiles(FloatVectorLSM& lsm) {
  auto files = VERIFY_RESULT(vector_index::ListVectorLSMFiles(lsm.TEST_GetEnv(), lsm.StorageDir()));
  // yb_hnsw stores payloads in the chunk file itself, so there are no separate payload files.
  SCHECK(!files.has_payload_files, IllegalState, "Unexpected payload file");
  return std::move(files.manifest_and_chunk_files);
}

Status VectorLSMTestBase::WaitForFiles(FloatVectorLSM& lsm, const std::string& expected) {
  std::string files;
  auto status = LoggedWaitFor(
      [this, &lsm, &expected, &files]() -> Result<bool> {
        files = AsString(VERIFY_RESULT(GetFiles(lsm)));
        return files == expected;
      },
      10s * kTimeMultiplier, "Expected files on disk", MonoDelta::FromMilliseconds(100),
      /* delay_multiplier = */ 1.0);
  if (!status.ok()) {
    return status.CloneAndAppend(Format("files: $0, expected: $1", files, expected));
  }
  return status;
}

MergeFilterPtr VectorLSMTestBase::GetMergeFilter() {
  if (!merge_filter_) {
    SetMergeFilter(storage::FilterDecision::kKeep);
  }
  auto filter = [this](VectorId vector_id, Slice payload) {
    std::lock_guard lock(merge_filter_mutex_);
    return merge_filter_->Filter(vector_id, payload);
  };
  return std::make_unique<FilterProxy<decltype(filter)>>(std::move(filter));
}

void VectorLSMTestBase::SetMergeFilter(MergeFilterPtr&& filter) {
  std::lock_guard lock(merge_filter_mutex_);
  merge_filter_ = std::move(filter);
}

void VectorLSMTestBase::TestFlushRetirement(bool fail) {
  Status status;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  CountDownLatch retiring(1), release(1), completed(1);
  auto* sync = SyncPoint::GetInstance();
  if (fail) {
    sync->SetCallBack("VectorLSM::DoSaveChunk:Status", [](void* arg) {
      *static_cast<Status*>(arg) = STATUS(IOError, "injected vector save failure");
    });
  }
  sync->SetCallBack("VectorLSM::SaveChunk:BeforeRetirement", [&](void* arg) {
    if (arg == &lsm) {
      retiring.CountDown();
      release.Wait();
    }
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    release.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  ASSERT_OK(lsm.Flush(/* wait = */ false));
  ASSERT_TRUE(retiring.WaitFor(5s));
  threads.AddThreadFunctor([&] {
    status = lsm.WaitForFlush();
    completed.CountDown();
  });
  ASSERT_FALSE(completed.WaitFor(20ms));
  release.CountDown();
  ASSERT_TRUE(completed.WaitFor(5s));
  threads.JoinAll();
  if (fail) {
    ASSERT_TRUE(status.IsIOError()) << status;
    ASSERT_TRUE(lsm.Flush(false).IsIOError());
    ASSERT_TRUE(InsertRandom(lsm, 4, 1).IsIOError());
    ASSERT_TRUE(lsm.WaitForFlush().IsIOError());
  } else {
    ASSERT_OK(status);
  }
}

TEST_P(VectorLSMTest, FlushWaitsForRetirement) {
  TestFlushRetirement(false);
}

TEST_P(VectorLSMTest, FlushErrorWaitsForRetirement) {
  TestFlushRetirement(true);
}

void VectorLSMTestBase::TestOutOfOrderFlush(bool fail) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  CountDownLatch first_saving(1), release_first(1), completed(1);
  std::atomic<size_t> saves{0};
  Status status;
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("VectorLSM::DoSaveChunk:Status", [&](void* arg) {
    if (saves.fetch_add(1) == 0) {
      first_saving.CountDown();
      release_first.Wait();
      if (fail) {
        *static_cast<Status*>(arg) = STATUS(IOError, "injected earlier chunk failure");
      }
    }
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    release_first.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  ASSERT_OK(lsm.Flush(/* wait = */ false));
  ASSERT_TRUE(first_saving.WaitFor(5s * kTimeMultiplier));
  ASSERT_OK(lsm.GetFlushStatus());
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  threads.AddThreadFunctor([&] {
    status = lsm.Flush(/* wait = */ true);
    completed.CountDown();
  });
  // B has saved and retired, but cannot enter the manifest ahead of A. No B task remains to
  // discover A's eventual failure and complete B's synchronous promise.
  ASSERT_OK(WaitFor([&] {
    return lsm.NumSavedImmutableChunks() == 1 && lsm.TEST_PendingSaveTasks() == 1;
  }, 5s * kTimeMultiplier, "later save task retired"));
  ASSERT_FALSE(completed.WaitFor(20ms));
  release_first.CountDown();
  ASSERT_TRUE(completed.WaitFor(5s * kTimeMultiplier));
  threads.JoinAll();
  if (fail) {
    ASSERT_TRUE(status.IsIOError()) << status;
    ASSERT_TRUE(lsm.GetFlushStatus().IsIOError());
    ASSERT_TRUE(lsm.WaitForFlush().IsIOError());
  } else {
    ASSERT_OK(status);
    ASSERT_OK(lsm.GetFlushStatus());
    ASSERT_OK(lsm.WaitForFlush());
  }
}

TEST_P(VectorLSMTest, OutOfOrderSynchronousFlush) {
  TestOutOfOrderFlush(false);
}

TEST_P(VectorLSMTest, EarlierFailureCompletesSynchronousFlush) {
  TestOutOfOrderFlush(true);
}

TEST_P(VectorLSMTest, ManifestFailureReleasesCompactionWaiter) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));
  for (size_t i = 0; i != 2; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, 4, 8));
  }
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  CountDownLatch writing(1), release(1), waiting(1), completed(1), shutdown_done(1);
  Status status;
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("VectorLSM::AddChunkToManifest:Status", [&](void* arg) {
    writing.CountDown();
    release.Wait();
    *static_cast<Status*>(arg) = STATUS(IOError, "injected manifest failure");
  });
  sync->SetCallBack("VectorLSM::AcquireManifest:Waiting", [&](void* arg) {
    if (arg == &lsm) {
      waiting.CountDown();
    }
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    release.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  ASSERT_OK(lsm.Flush(/* wait = */ false));
  ASSERT_TRUE(writing.WaitFor(5s * kTimeMultiplier));
  threads.AddThreadFunctor([&] {
    status = lsm.Compact(/* wait = */ true);
    completed.CountDown();
  });
  ASSERT_TRUE(waiting.WaitFor(5s * kTimeMultiplier));
  ASSERT_FALSE(completed.WaitFor(20ms));
  release.CountDown();
  ASSERT_TRUE(completed.WaitFor(5s * kTimeMultiplier));
  threads.JoinAll();
  ASSERT_TRUE(status.IsIOError()) << status;
  ASSERT_TRUE(lsm.WaitForFlush().IsIOError());
  ASSERT_TRUE(lsm.Compact(/* wait = */ true).IsIOError());
  threads.AddThreadFunctor([&] {
    lsm.StartShutdown();
    lsm.CompleteShutdown();
    shutdown_done.CountDown();
  });
  ASSERT_TRUE(shutdown_done.WaitFor(5s * kTimeMultiplier));
  threads.JoinAll();
}

TEST_P(VectorLSMTest, Simple) {
  constexpr size_t kDimensions = 4;

  FloatVectorLSM lsm;
  ASSERT_OK(InitVectorLSM(lsm, kDimensions, 1000));

  VerifyVectorLSM(lsm, kDimensions);
}

TEST_P(VectorLSMTest, MultipleChunks) {
  constexpr size_t kDimensions = 9;
  constexpr size_t kChunkSize  = 2 * kDefaultChunkSize;
  static_assert(GetNumEntriesByDimensions(kDimensions) > 2 * kChunkSize);

  FloatVectorLSM lsm;
  ASSERT_OK(InitVectorLSM(lsm, kDimensions, kChunkSize));
  ASSERT_GT(lsm.NumImmutableChunks(), 1);

  VerifyVectorLSM(lsm, kDimensions);
}

TEST_P(VectorLSMTest, SingleChunkSimpleCompaction) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumEntries = GetNumEntriesByDimensions(kDimensions);

  // Turn off background compactions to not interfere with manual compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_EQ(0, lsm.TEST_NextManifestFileNo());

  // Empty compaction, nothing is compacted.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(0, lsm.TEST_NextManifestFileNo());

  ASSERT_OK(InsertCube(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_EQ(kNumEntries, inserted_entries_.size());
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_EQ(0, lsm.NumImmutableChunks());

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(1, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  // Compact single file into a single file.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(2, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  // Compact single file into a single file again.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(3, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  ASSERT_OK(WaitForFiles(lsm, "[0.meta, 1.meta, 2.meta, vectorindex_3]"));
}

// AdvanceFlushedFrontier keeps a single chunk without a file however often it is called, also
// across a reopen, and the flushed frontier is the largest one recorded.
TEST_F(VectorLSMHnswlibTest, AdvanceFlushedFrontierKeepsOneFrontierOnlyChunk) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumAdvances = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  std::string test_dir;
  ASSERT_OK(Env::Default()->GetTestDirectory(&test_dir));
  const auto storage_dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");
  auto open = [this, &storage_dir](FloatVectorLSM& lsm) {
    return OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker = */ {}, storage_dir);
  };
  auto flushed_vertex_id = [](FloatVectorLSM& lsm) -> std::optional<VectorId> {
    auto frontier = lsm.GetFlushedFrontier();
    if (!frontier) {
      return std::nullopt;
    }
    return down_cast<const TestFrontier&>(*frontier).vertex_id();
  };

  std::optional<VectorId> expected;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm));
    ASSERT_OK(InsertCube(lsm, kDimensions, kDefaultChunkSize));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

    TestFrontiers frontiers;
    frontiers.Largest().SetVertexId(VectorId::GenerateRandom());
    // Refused while there are unflushed entries.
    ASSERT_FALSE(ASSERT_RESULT(lsm.AdvanceFlushedFrontier(frontiers)));

    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_EQ(1, lsm.NumImmutableChunks());
    expected = flushed_vertex_id(lsm);

    for (size_t i = 0; i != kNumAdvances; ++i) {
      auto vertex_id = VectorId::GenerateRandom();
      frontiers.Largest().SetVertexId(vertex_id);
      ASSERT_TRUE(ASSERT_RESULT(lsm.AdvanceFlushedFrontier(frontiers)));
      if (!expected || *expected < vertex_id) {
        expected = vertex_id;
      }
      // The chunk is saved in the background, the next call needs it in the manifest.
      ASSERT_OK(WaitFor(
          [&lsm] {
            return lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue) ==
                   storage::FlushAbility::kNoNewData;
          },
          10s, "Frontier only chunk in manifest"));
      ASSERT_EQ(flushed_vertex_id(lsm), expected);
      ASSERT_EQ(2, lsm.NumImmutableChunks());
    }
  }

  // The manifest has a record per call, loading collapses them.
  FloatVectorLSM lsm;
  ASSERT_OK(open(lsm));
  ASSERT_EQ(2, lsm.NumImmutableChunks());
  ASSERT_EQ(flushed_vertex_id(lsm), expected);
}

// A lookup finds the deletions of the mutable chunk, and of the chunks not saved yet.
TEST_F(VectorLSMHnswlibTest, DeletionsLookup) {
  constexpr size_t kDimensions = 4;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  auto entries = RandomEntries(kDimensions, 2, store_vector_payload());
  TestFrontiers frontiers(entries);
  const vector_index::VectorLSMDeletionList first_deletions = {
    Deletion(entries[0].vector_id, HybridTime(20)),
  };
  // The hold keeps the flushed chunk from being saved.
  vector_index::VectorLSMChunkHolds holds;
  ASSERT_OK(lsm.Insert({entries[0]}, {
    .frontiers = &frontiers,
    .chunk_holds = &holds,
    .deletions = first_deletions,
  }));
  ASSERT_OK(lsm.Flush(/* wait = */ false));
  const vector_index::VectorLSMDeletionList second_deletions = {
    Deletion(entries[1].vector_id, HybridTime(30)),
  };
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = second_deletions }));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);

  auto lookup = lsm.DeletionsLookup();
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(entries[0].vector_id)), HybridTime(20));
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(entries[1].vector_id)), HybridTime(30));
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(VectorId::GenerateRandom())), HybridTime::kInvalid);

  holds.clear();
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  lookup = lsm.DeletionsLookup();
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(entries[0].vector_id)), HybridTime(20));
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(entries[1].vector_id)), HybridTime(30));
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(VectorId::GenerateRandom())), HybridTime::kInvalid);
}

void CheckDeletions(
    const FloatVectorLSM& lsm, const vector_index::VectorLSMDeletionList& deletions) {
  auto lookup = lsm.DeletionsLookup();
  for (const auto& deletion : deletions) {
    ASSERT_EQ(ASSERT_RESULT(lookup.Find(deletion.vector_id)), deletion.hybrid_time)
        << deletion.ToString();
  }
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(VectorId::GenerateRandom())), HybridTime::kInvalid);
}

// Saved chunks keep their deletions, also a chunk with only deletions, and so does the output of
// a compaction and a reopened storage.
TEST_F(VectorLSMHnswlibTest, DeletionsSavedAndCompacted) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;
  constexpr size_t kNumDeletions = 100;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto mem_tracker = MemTracker::CreateTracker("vector_lsm_deletions_saved_and_compacted");
  auto deletions_mem_tracker = MemTracker::FindOrCreateTracker("deletions", mem_tracker);
  auto entries = RandomEntries(kDimensions, 2 * kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  auto deletions = RandomDeletions(2 * kNumDeletions);
  deletions[0].vector_id = entries[0].vector_id;
  const auto first_entries = std::span(entries).first(kNumVectors);
  const auto first_deletions = std::span(deletions).first(kNumDeletions);

  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        mem_tracker));
    storage_dir = lsm.StorageDir();
    ASSERT_OK(lsm.Insert(
        FloatVectorLSM::InsertEntries(first_entries.begin(), first_entries.end()),
        { .frontiers = &frontiers, .deletions = first_deletions }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_OK(lsm.Insert({}, {
      .frontiers = &frontiers,
      .deletions = std::span(deletions).subspan(kNumDeletions),
    }));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_OK(lsm.Insert(
        FloatVectorLSM::InsertEntries(entries.begin() + kNumVectors, entries.end()),
        { .frontiers = &frontiers }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_EQ(lsm.NumImmutableChunks(), 3);
    ASSERT_NO_FATALS(CheckDeletions(lsm, deletions));

    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_EQ(lsm.NumImmutableChunks(), 1);
    ASSERT_EQ(ASSERT_RESULT(lsm.TotalEntries()), entries.size());
    ASSERT_NO_FATALS(CheckDeletions(lsm, deletions));
    ASSERT_OK(LoggedWaitFor(
        [&deletions_mem_tracker] { return deletions_mem_tracker->consumption() == 0; },
        5s, "Compacted deletions released"));
  }

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
  ASSERT_EQ(ASSERT_RESULT(lsm.TotalEntries()), entries.size());
  ASSERT_NO_FATALS(CheckDeletions(lsm, deletions));
}

// A compaction of chunks with only deletions writes them into a chunk without vectors.
TEST_F(VectorLSMHnswlibTest, CompactionOfDeletionsOnly) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumChunks = 3;
  constexpr size_t kNumDeletions = 50;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  TestFrontiers frontiers(RandomEntries(kDimensions, 1, store_vector_payload()));
  const auto deletions = RandomDeletions(kNumChunks * kNumDeletions);
  for (size_t i = 0; i != kNumChunks; ++i) {
    ASSERT_OK(lsm.Insert({}, {
      .frontiers = &frontiers,
      .deletions = std::span(deletions).subspan(i * kNumDeletions, kNumDeletions),
    }));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks);

  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
  ASSERT_EQ(ASSERT_RESULT(lsm.TotalEntries()), 0);
  ASSERT_NO_FATALS(CheckDeletions(lsm, deletions));
}

HybridTime FlushedHistoryCutoff(FloatVectorLSM& lsm) {
  auto frontier = lsm.GetFlushedFrontier();
  return frontier ? down_cast<const TestFrontier&>(*frontier).history_cutoff()
                  : HybridTime::kInvalid;
}

std::vector<VectorId> VectorIds(std::span<const FloatVectorLSM::InsertEntry> entries) {
  std::vector<VectorId> result;
  result.reserve(entries.size());
  for (const auto& entry : entries) {
    result.push_back(entry.vector_id);
  }
  return result;
}

// Returns the ids of the vectors in the chunks in the manifest.
Result<std::set<VectorId>> StoredVectorIds(const FloatVectorLSM& lsm) {
  std::set<VectorId> result;
  for (const auto& index : VERIFY_RESULT(lsm.ManifestIndexes())) {
    auto it = index->CreateIterator();
    for (; it->Valid(); it->Next()) {
      result.insert(it->Entry().vector_id);
    }
    RETURN_NOT_OK(it->status());
  }
  return result;
}

// A compaction removes the vectors deleted at or below the cutoff and drops their deletions. It
// keeps the vectors deleted above it, with their deletions, and records the cutoff in the frontier,
// also across a reopen.
TEST_F(VectorLSMHnswlibTest, CompactionAppliesDeletions) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 16;
  const HybridTime kCutoff(30);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto entries = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  const auto ids = VectorIds(entries);
  // The vectors of the first quarter are deleted below the cutoff, of the second quarter at it,
  // and of the third quarter above it.
  vector_index::VectorLSMDeletionList deletions;
  for (size_t i = 0; i != kNumVectors * 3 / 4; ++i) {
    const auto quarter = i / (kNumVectors / 4);
    deletions.push_back(Deletion(ids[i], HybridTime(20 + quarter * 10)));
  }
  const auto removed = std::span(deletions).first(kNumVectors / 2);
  const auto kept = std::span(deletions).subspan(kNumVectors / 2);

  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    ASSERT_OK(lsm.Insert(entries, {
      .frontiers = &frontiers,
      .min_vector_hybrid_time = HybridTime(10),
    }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_EQ(lsm.NumImmutableChunks(), 2);
    ASSERT_EQ(FlushedHistoryCutoff(lsm), HybridTime::kInvalid);

    deletions_cutoff_ = kCutoff;
    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_EQ(FlushedHistoryCutoff(lsm), kCutoff);
  }

  // Back to no cutoff, which keeps the cutoff recorded by the past compaction.
  deletions_cutoff_ = HybridTime::kMin;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(FlushedHistoryCutoff(lsm), kCutoff);

  std::set<VectorId> expected(ids.begin() + kNumVectors / 2, ids.end());
  ASSERT_EQ(ASSERT_RESULT(StoredVectorIds(lsm)), expected);
  ASSERT_NO_FATALS(
      CheckDeletions(lsm, vector_index::VectorLSMDeletionList(kept.begin(), kept.end())));
  auto lookup = lsm.DeletionsLookup();
  for (const auto& deletion : removed) {
    ASSERT_EQ(ASSERT_RESULT(lookup.Find(deletion.vector_id)), HybridTime::kInvalid)
        << deletion.ToString();
  }
}

// A compaction keeps a deletion at or below the cutoff while a chunk it does not compact could
// hold the vector: a chunk with a vector written at or below the deletion time.
TEST_F(VectorLSMHnswlibTest, CompactionKeepsDeletionsForOtherChunks) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto entries = RandomEntries(kDimensions, 2 * kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  const auto ids = VectorIds(entries);
  const auto first_entries = std::span(entries).first(kNumVectors);
  const vector_index::VectorLSMDeletionList deletions = {
    Deletion(ids[0], HybridTime(12)),
    Deletion(ids[1], HybridTime(20)),
  };

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(lsm.Insert(
      FloatVectorLSM::InsertEntries(first_entries.begin(), first_entries.end()), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(10),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  // The mutable chunk could hold the vectors deleted at or after 15.
  ASSERT_OK(lsm.Insert(
      FloatVectorLSM::InsertEntries(entries.begin() + kNumVectors, entries.end()), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(15),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  deletions_cutoff_ = HybridTime(30);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
  ASSERT_EQ(ASSERT_RESULT(lsm.TotalEntries()), 2 * kNumVectors - 2);
  auto lookup = lsm.DeletionsLookup();
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(ids[0])), HybridTime::kInvalid);
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(ids[1])), HybridTime(20));
}

// The deletions not saved yet keep the cutoff below them: in the mutable chunk, or with
// in_saving_chunk in a chunk that left it and is being saved.
void VectorLSMHnswlibTest::TestCompactionCutoffBelowUnsavedDeletions(
    InSavingChunk in_saving_chunk) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto entries = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  const auto ids = VectorIds(entries);

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(lsm.Insert(entries, {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(10),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  const vector_index::VectorLSMDeletionList saved_deletions = {
    Deletion(ids[0], HybridTime(15)),
    Deletion(ids[1], HybridTime(25)),
  };
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = saved_deletions }));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  const vector_index::VectorLSMDeletionList unsaved_deletions = {
    Deletion(ids[2], HybridTime(20)),
  };
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = unsaved_deletions }));

  std::atomic<bool> save_reached{false};
  CountDownLatch save_blocked(1);
  CountDownLatch release_save(1);
  auto* sync_point = SyncPoint::GetInstance();
  auto cleanup = ScopeExit([sync_point, &release_save] {
    release_save.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });
  if (in_saving_chunk) {
    sync_point->SetCallBack(
        "VectorLSM::DoSaveChunk:BeforeManifestCheck",
        [&save_reached, &save_blocked, &release_save](void*) {
          if (!save_reached.exchange(true)) {
            save_blocked.CountDown();
            release_save.Wait();
          }
        });
    sync_point->EnableProcessing();
    ASSERT_OK(lsm.Flush(/* wait = */ false));
    ASSERT_TRUE(save_blocked.WaitFor(30s * kTimeMultiplier));
    ASSERT_EQ(lsm.NumImmutableChunks(), 3);
  }

  deletions_cutoff_ = HybridTime(30);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(FlushedHistoryCutoff(lsm), HybridTime(19));
  if (in_saving_chunk) {
    release_save.CountDown();
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }
  std::set<VectorId> expected(ids.begin() + 1, ids.end());
  ASSERT_EQ(ASSERT_RESULT(StoredVectorIds(lsm)), expected);
  ASSERT_NO_FATALS(CheckDeletions(lsm, {saved_deletions[1], unsaved_deletions[0]}));
}

TEST_F(VectorLSMHnswlibTest, CompactionCutoffBelowUnsavedDeletions) {
  TestCompactionCutoffBelowUnsavedDeletions(InSavingChunk::kFalse);
}

TEST_F(VectorLSMHnswlibTest, CompactionCutoffBelowDeletionsOfSavingChunk) {
  TestCompactionCutoffBelowUnsavedDeletions(InSavingChunk::kTrue);
}

// A chunk written by a release before the hybrid times of chunks has neither of them in the
// manifest, and is read as one that could hold a vector of any time. So a compaction of the other
// chunks keeps the deletions of the vectors it could hold, and a compaction of it records that its
// output could too.
TEST_F(VectorLSMHnswlibTest, CompactionWithChunkWithoutHybridTimes) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;
  const HybridTime kCutoff(30);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  // A background compaction merges the two latest chunks only.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) = -1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_min_merge_width) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_max_merge_width) = 2;

  auto entries = RandomEntries(kDimensions, 3 * kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  const auto ids = VectorIds(entries);
  auto entries_of_chunk = [&entries](size_t chunk) {
    auto begin = entries.begin() + chunk * kNumVectors;
    return FloatVectorLSM::InsertEntries(begin, begin + kNumVectors);
  };
  auto manifest_chunks = [](const FloatVectorLSM& lsm) {
    return LoadAliveManifestChunks(lsm.TEST_GetEnv(), lsm.StorageDir());
  };

  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    // Without the hybrid time of its vectors, as an older release.
    ASSERT_OK(lsm.Insert(entries_of_chunk(0), { .frontiers = &frontiers }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }
  // Proto3 does not write the zero fields, so the chunk is in the manifest as an older release
  // writes it.
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  auto chunks = ASSERT_RESULT(manifest_chunks(lsm));
  ASSERT_EQ(chunks.size(), 1);
  ASSERT_EQ(chunks[0].min_vector_hybrid_time(), 0);
  ASSERT_EQ(chunks[0].deletions_applied_hybrid_time(), 0);

  const vector_index::VectorLSMDeletionList deletions = {
    Deletion(ids[0], HybridTime(12)),
    Deletion(ids[kNumVectors], HybridTime(12)),
  };
  ASSERT_OK(lsm.Insert(entries_of_chunk(1), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(10),
  }));
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));

  deletions_cutoff_ = kCutoff;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
  ASSERT_OK(lsm.Insert(entries_of_chunk(2), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(10),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_OK(LoggedWaitFor(
      [&lsm] { return lsm.NumImmutableChunks() == 2; }, 30s * kTimeMultiplier,
      "Background compaction"));
  ASSERT_OK(WaitForCompactionsDone(lsm));

  // The vector of the compacted chunk is removed, but the old chunk could still hold it, so its
  // deletion stays, as the one of the vector the old chunk holds.
  std::set<VectorId> expected(ids.begin(), ids.end());
  expected.erase(ids[kNumVectors]);
  ASSERT_EQ(ASSERT_RESULT(StoredVectorIds(lsm)), expected);
  ASSERT_NO_FATALS(CheckDeletions(lsm, deletions));
  chunks = ASSERT_RESULT(manifest_chunks(lsm));
  ASSERT_EQ(chunks.size(), 2);
  ASSERT_EQ(chunks[0].min_vector_hybrid_time(), 0);
  ASSERT_EQ(chunks[1].min_vector_hybrid_time(), HybridTime(10).ToUint64());
  ASSERT_EQ(chunks[1].deletions_applied_hybrid_time(), kCutoff.ToUint64());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  expected.erase(ids[0]);
  ASSERT_EQ(ASSERT_RESULT(StoredVectorIds(lsm)), expected);
  auto lookup = lsm.DeletionsLookup();
  for (const auto& deletion : deletions) {
    ASSERT_EQ(ASSERT_RESULT(lookup.Find(deletion.vector_id)), HybridTime::kInvalid)
        << deletion.ToString();
  }
  chunks = ASSERT_RESULT(manifest_chunks(lsm));
  ASSERT_EQ(chunks.size(), 1);
  ASSERT_EQ(chunks[0].min_vector_hybrid_time(), 0);
  ASSERT_EQ(chunks[0].deletions_applied_hybrid_time(), kCutoff.ToUint64());
}

// Deletions count toward the capacity of the mutable chunk, so a chunk which receives only
// deletions rolls too, and the vectors that follow go to the next chunk.
TEST_F(VectorLSMHnswlibTest, DeletionsRollChunk) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumDeletions = 4096;
  constexpr size_t kBatchSize = 16;
  constexpr size_t kNumVectors = 16;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  TestFrontiers frontiers(RandomEntries(kDimensions, 1, store_vector_payload()));
  const auto deletions = RandomDeletions(kNumDeletions);
  for (size_t i = 0; i < deletions.size(); i += kBatchSize) {
    ASSERT_OK(lsm.Insert({}, {
      .frontiers = &frontiers,
      .deletions = std::span(deletions).subspan(i, kBatchSize),
    }));
  }
  ASSERT_GT(lsm.NumImmutableChunks(), 1);
  ASSERT_OK(lsm.WaitForFlush());
  ASSERT_OK(lsm.Insert(RandomEntries(kDimensions, kNumVectors, store_vector_payload()), {
    .frontiers = &frontiers,
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(ASSERT_RESULT(lsm.TotalEntries()), kNumVectors);
}

// The deletions of the mutable chunk also limit the vectors it takes.
TEST_F(VectorLSMHnswlibTest, DeletionsLimitVectors) {
  constexpr size_t kDimensions = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  TestFrontiers frontiers(RandomEntries(kDimensions, 1, store_vector_payload()));
  auto insert_deletion = [&lsm, &frontiers] {
    return lsm.Insert({}, { .frontiers = &frontiers, .deletions = RandomDeletions(1) });
  };
  size_t chunk_deletions = 0;
  while (lsm.NumImmutableChunks() == 0) {
    ASSERT_OK(insert_deletion());
    ++chunk_deletions;
  }
  // The deletion that rolled the chunk is in the next one, fill half of that.
  --chunk_deletions;
  for (size_t i = 1; i < chunk_deletions / 2; ++i) {
    ASSERT_OK(insert_deletion());
  }
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);

  ASSERT_OK(lsm.Insert(RandomEntries(kDimensions, kDefaultChunkSize, store_vector_payload()), {
    .frontiers = &frontiers,
  }));
  ASSERT_EQ(lsm.NumImmutableChunks(), 2);
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
}

// A chunk with only the frontiers of empty inserts has new data when asked to include such
// chunks, and its frontiers reach the flushed frontier by a flush. Repeated flushes of such chunks
// keep one chunk.
TEST_F(VectorLSMHnswlibTest, FrontiersOnlyChunk) {
  constexpr size_t kDimensions = 4;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared));
  ASSERT_EQ(lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue),
            storage::FlushAbility::kNoNewData);

  const auto vertex_id = VectorId::GenerateRandom();
  TestFrontiers frontiers;
  frontiers.Largest().SetVertexId(vertex_id);
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers }));
  ASSERT_EQ(lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kFalse),
            storage::FlushAbility::kNoNewData);
  ASSERT_EQ(lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue),
            storage::FlushAbility::kHasNewData);

  // The flushed frontier must not pass the unsaved frontiers.
  TestFrontiers advance;
  advance.Largest().SetVertexId(VectorId::GenerateRandom());
  ASSERT_FALSE(ASSERT_RESULT(lsm.AdvanceFlushedFrontier(advance)));

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue),
            storage::FlushAbility::kNoNewData);
  auto flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).vertex_id(), vertex_id);
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);

  const auto next_vertex_id = VectorId::GenerateRandom();
  frontiers.Largest().SetVertexId(next_vertex_id);
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers }));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
  flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(
      down_cast<const TestFrontier&>(*flushed).vertex_id(), std::max(vertex_id, next_vertex_id));
}

// Flushes of frontiers only chunks keep one chunk, the manifest is rewritten once it holds
// vector_index_max_manifest_updates updates, and a reopen restores the same frontiers.
TEST_F(VectorLSMHnswlibTest, FrontiersOnlyChunkManifest) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kMaxManifestUpdates = 3;
  constexpr size_t kNumFlushes = 7;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_max_manifest_updates) = kMaxManifestUpdates;

  std::string test_dir;
  ASSERT_OK(Env::Default()->GetTestDirectory(&test_dir));
  const auto dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");

  VectorId max_vertex_id;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker= */ {}, dir));
    for (size_t i = 0; i != kNumFlushes; ++i) {
      TestFrontiers frontiers;
      const auto vertex_id = VectorId::GenerateRandom();
      max_vertex_id = std::max(max_vertex_id, vertex_id);
      frontiers.Largest().SetVertexId(vertex_id);
      ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers }));
      ASSERT_OK(lsm.Flush(/* wait = */ true));
      ASSERT_EQ(lsm.NumImmutableChunks(), 1);
    }
    lsm.StartShutdown();
    // Waits for the save tasks, so for the rewrite too.
    lsm.CompleteShutdown();
    // The first manifest file, then a rewrite per kMaxManifestUpdates - 1 more updates.
    const auto next_file_no = lsm.TEST_NextManifestFileNo();
    ASSERT_EQ(next_file_no, 1 + (kNumFlushes - 1) / (kMaxManifestUpdates - 1));
    // A rewrite deletes the files it replaces.
    auto files = ASSERT_RESULT(GetFiles(lsm));
    std::erase_if(files, [](const auto& file) { return !file.ends_with(".meta"); });
    ASSERT_EQ(files, std::vector<std::string>{Format("$0.meta", next_file_no - 1)});
  }

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker= */ {}, dir));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
  auto flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).vertex_id(), max_vertex_id);
}

// The frontiers of inserts are applied once each, in insert order, even when the tasks of a later
// insert finish first.
TEST_F(VectorLSMHnswlibTest, FrontiersAppliedInInsertOrder) {
  constexpr size_t kDimensions = 4;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  CountDownLatch first_task_started(1);
  CountDownLatch resume_first_task(1);
  CountDownLatch task_done(1);
  std::atomic<size_t> started_tasks{0};
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("VectorLSMInsertTask::Run:Begin", [&](void*) {
    if (started_tasks.fetch_add(1) == 0) {
      first_task_started.CountDown();
      resume_first_task.Wait();
    }
  });
  sync->SetCallBack("VectorLSMInsertTask::Run:End", [&](void*) {
    task_done.CountDown();
  });
  sync->EnableProcessing();
  auto cleanup = ScopeExit([sync] {
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  auto resume_on_failure = ScopeExit([&resume_first_task] { resume_first_task.CountDown(); });

  // One vector, so one task per insert.
  auto insert = [this, &lsm](const std::string& name) -> Status {
    auto entries = RandomEntries(kDimensions, 1, store_vector_payload());
    TestFrontiers frontiers(entries);
    frontiers.Largest().SetUpdateLog(name);
    return lsm.Insert(std::move(entries), { .frontiers = &frontiers });
  };
  ASSERT_OK(insert("a"));
  ASSERT_TRUE(first_task_started.WaitFor(10s * kTimeMultiplier));
  ASSERT_OK(insert("b"));
  // The task of the second insert is done while the first one is still held.
  ASSERT_TRUE(task_done.WaitFor(10s * kTimeMultiplier));
  resume_first_task.CountDown();
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  auto flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).update_log(), "ab");
}

Status InsertFrontiersAndFlush(FloatVectorLSM& lsm) {
  TestFrontiers frontiers;
  frontiers.Largest().SetVertexId(VectorId::GenerateRandom());
  RETURN_NOT_OK(lsm.Insert({}, { .frontiers = &frontiers }));
  return lsm.Flush(/* wait = */ true);
}

// A reopen keeps frontiers only chunks apart when a chunk with a file is between them.
TEST_F(VectorLSMHnswlibTest, FrontiersOnlyChunksAroundChunkWithFile) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  std::string test_dir;
  ASSERT_OK(Env::Default()->GetTestDirectory(&test_dir));
  const auto dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");

  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker= */ {}, dir));
    ASSERT_OK(InsertFrontiersAndFlush(lsm));
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumVectors));
    ASSERT_OK(InsertFrontiersAndFlush(lsm));
    ASSERT_EQ(lsm.NumImmutableChunks(), 3);
    lsm.StartShutdown();
    lsm.CompleteShutdown();
  }

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker= */ {}, dir));
  ASSERT_EQ(lsm.NumImmutableChunks(), 3);
}

// A background compaction of a frontiers only chunk drops its manifest record, so a reopen
// does not bring the chunk back and apply its frontiers again.
TEST_F(VectorLSMHnswlibTest, CompactedFrontiersOnlyChunk) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  std::string test_dir;
  ASSERT_OK(Env::Default()->GetTestDirectory(&test_dir));
  const auto dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");

  size_t num_chunks;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker= */ {}, dir));
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumVectors));
    ASSERT_OK(InsertFrontiersAndFlush(lsm));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_min_merge_width) = 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) = 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumVectors));
    // Any compaction takes the frontiers only chunk, it is between the other two.
    ASSERT_OK(LoggedWaitFor(
        [&lsm] { return lsm.NumImmutableChunks() < 3; }, 30s * kTimeMultiplier,
        "Background compaction"));
    ASSERT_OK(WaitForCompactionsDone(lsm));
    num_chunks = lsm.NumImmutableChunks();
    ASSERT_EQ(ASSERT_RESULT(NumChunks(dir)), num_chunks);
    lsm.StartShutdown();
    lsm.CompleteShutdown();
  }

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker= */ {}, dir));
  ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks);
}

// The deletions are tracked until their chunk is saved.
TEST_F(VectorLSMHnswlibTest, DeletionsMemTracking) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumDeletions = 100;

  auto mem_tracker = MemTracker::CreateTracker("vector_lsm_deletions_mem_tracking");
  auto deletions_mem_tracker = MemTracker::FindOrCreateTracker("deletions", mem_tracker);
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared, mem_tracker));
  TestFrontiers frontiers(RandomEntries(kDimensions, 1, store_vector_payload()));
  ASSERT_OK(lsm.Insert({}, {
    .frontiers = &frontiers,
    .deletions = RandomDeletions(kNumDeletions),
  }));
  ASSERT_GE(
      deletions_mem_tracker->consumption(),
      kNumDeletions * sizeof(vector_index::VectorLSMDeletion));
  // A chunk with only deletions is flushed too.
  ASSERT_EQ(lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue),
            storage::FlushAbility::kHasNewData);
  ASSERT_FALSE(ASSERT_RESULT(lsm.AdvanceFlushedFrontier(frontiers)));

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_OK(LoggedWaitFor(
      [&deletions_mem_tracker] { return deletions_mem_tracker->consumption() == 0; },
      5s, "Saved deletions released"));
}

// A chunk is saved only after the deletions of the inserts registered on it are in its index.
TEST_F(VectorLSMHnswlibTest, DeletionsBeforeSave) {
  constexpr size_t kDimensions = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  TestFrontiers frontiers(RandomEntries(kDimensions, 1, store_vector_payload()));
  const auto deletions = RandomDeletions(1);

  CountDownLatch insert_paused(1);
  CountDownLatch resume_insert(1);
  std::atomic<bool> save_started{false};
  // The deletion lookup when the save started.
  Result<HybridTime> found_at_save = HybridTime::kInvalid;
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("VectorLSM::Insert:BeforeInsertDeletions", [&](void*) {
    insert_paused.CountDown();
    resume_insert.Wait();
  });
  sync->SetCallBack("VectorLSM::DoSaveChunk:Status", [&](void*) {
    found_at_save = lsm.DeletionsLookup().Find(deletions[0].vector_id);
    save_started = true;
  });
  sync->EnableProcessing();
  auto cleanup = ScopeExit([sync] {
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });

  TestThreadHolder threads;
  threads.AddThreadFunctor([&lsm, &frontiers, &deletions] {
    ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
  });
  // Lets the insert finish before the join when an assertion below fails.
  auto resume_on_failure = ScopeExit([&resume_insert] { resume_insert.CountDown(); });
  ASSERT_TRUE(insert_paused.WaitFor(10s * kTimeMultiplier));
  ASSERT_OK(lsm.Flush(/* wait = */ false));
  // Gives a save that does not wait for the insert the time to start.
  SleepFor(200ms * kTimeMultiplier);
  ASSERT_FALSE(save_started);

  resume_insert.CountDown();
  threads.JoinAll();
  ASSERT_OK(lsm.WaitForFlush());
  ASSERT_TRUE(save_started);
  ASSERT_EQ(ASSERT_RESULT(std::move(found_at_save)), deletions[0].hybrid_time);
}

// Reporting a failed chunk save must not clear it: the chunk stays in the updates queue, so the
// flush wait and shutdown return only while the index stays failed.
TEST_F(VectorLSMHnswlibTest, SaveFailureSurvivesFrontierUpdates) {
  constexpr size_t kDimensions = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(InsertCube(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("VectorLSM::DoSaveChunk:Status", [](void* arg) {
    *static_cast<Status*>(arg) = STATUS(IOError, "injected chunk save failure");
  });
  sync->EnableProcessing();
  auto cleanup = ScopeExit([sync] {
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  ASSERT_TRUE(lsm.Flush(/* wait = */ true).IsIOError());
  sync->DisableProcessing();

  TestFrontiers frontiers;
  frontiers.Largest().SetVertexId(VectorId::GenerateRandom());
  for (int i = 0; i != 2; ++i) {
    auto advanced = lsm.AdvanceFlushedFrontier(frontiers);
    ASSERT_NOK(advanced);
    ASSERT_TRUE(advanced.status().IsIOError()) << advanced.status();
    ASSERT_TRUE(lsm.ModifyChunkFrontiers([](storage::UserFrontiers&) {}).IsIOError());
  }
  ASSERT_TRUE(lsm.GetFlushStatus().IsIOError());
  ASSERT_TRUE(lsm.WaitForFlush().IsIOError());
}

// Unlike adding a chunk, ModifyChunkFrontiers can move the flushed frontier backwards, and the
// change survives reopening the index. It refuses while entries or frontiers are unflushed.
TEST_F(VectorLSMHnswlibTest, ModifyChunkFrontiers) {
  constexpr size_t kDimensions = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  std::string test_dir;
  ASSERT_OK(Env::Default()->GetTestDirectory(&test_dir));
  const auto storage_dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");
  auto open = [this, &storage_dir](FloatVectorLSM& lsm) {
    return OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker = */ {}, storage_dir);
  };
  auto flushed_vertex_id = [](FloatVectorLSM& lsm) -> std::optional<VectorId> {
    auto frontier = lsm.GetFlushedFrontier();
    if (!frontier) {
      return std::nullopt;
    }
    return down_cast<const TestFrontier&>(*frontier).vertex_id();
  };
  // Below any vertex id the inserts generate, so the flushed frontier has to move backwards.
  const auto kTarget = VectorId::Nil();
  auto set_target = [&kTarget](storage::UserFrontiers& frontiers) {
    down_cast<TestFrontier&>(frontiers.Smallest()).SetVertexId(kTarget);
    down_cast<TestFrontier&>(frontiers.Largest()).SetVertexId(kTarget);
  };

  size_t num_chunks = 0;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm));
    ASSERT_OK(InsertCube(lsm, kDimensions, kDefaultChunkSize));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_NOK(lsm.ModifyChunkFrontiers(set_target));
    ASSERT_OK(lsm.Flush(/* wait = */ true));

    TestFrontiers empty_insert_frontiers;
    empty_insert_frontiers.Largest().SetVertexId(VectorId::GenerateRandom());
    ASSERT_OK(lsm.Insert({}, { .frontiers = &empty_insert_frontiers }));
    ASSERT_NOK(lsm.ModifyChunkFrontiers(set_target));
    ASSERT_OK(lsm.Flush(/* wait = */ true));

    // Next to the chunk with the vectors, a chunk without a file, which only carries a frontier.
    TestFrontiers frontiers;
    frontiers.Largest().SetVertexId(VectorId::GenerateRandom());
    ASSERT_TRUE(ASSERT_RESULT(lsm.AdvanceFlushedFrontier(frontiers)));
    ASSERT_OK(WaitFor(
        [&lsm] {
          return lsm.GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue) ==
                 storage::FlushAbility::kNoNewData;
        },
        10s, "Frontier only chunk in manifest"));
    num_chunks = lsm.NumImmutableChunks();
    ASSERT_EQ(num_chunks, 2);
    auto flushed = flushed_vertex_id(lsm);
    ASSERT_TRUE(flushed.has_value());
    ASSERT_NE(*flushed, kTarget);

    ASSERT_OK(lsm.ModifyChunkFrontiers(set_target));
    ASSERT_EQ(flushed_vertex_id(lsm), kTarget);
    ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks);
    VerifyVectorLSM(lsm, kDimensions);
  }

  FloatVectorLSM lsm;
  ASSERT_OK(open(lsm));
  ASSERT_EQ(flushed_vertex_id(lsm), kTarget);
  ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks);
  VerifyVectorLSM(lsm, kDimensions);
}

// The chunk VectorLSMMetadataModifyChunkFrontiers adds has no file, so it holds no vectors, though
// its manifest entry has no hybrid times. A compaction of it keeps the times of the other inputs.
TEST_F(VectorLSMHnswlibTest, CompactionWithChunkWithoutFile) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;
  const HybridTime kMinVector(10);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto entries = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    ASSERT_OK(lsm.Insert(entries, {
      .frontiers = &frontiers,
      .min_vector_hybrid_time = kMinVector,
    }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }

  auto* env = Env::Default();
  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMMetadataModifyChunkFrontiers(
      env, storage_dir, [] { return std::make_unique<TestFrontiers>(); },
      [](storage::UserFrontiers&) {}, TestFrontiers())));
  auto chunks = ASSERT_RESULT(LoadAliveManifestChunks(env, storage_dir));
  ASSERT_EQ(chunks.size(), 2);
  ASSERT_EQ(chunks[1].serial_no(), 0);
  ASSERT_EQ(chunks[1].min_vector_hybrid_time(), 0);

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  deletions_cutoff_ = HybridTime(30);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  chunks = ASSERT_RESULT(LoadAliveManifestChunks(env, storage_dir));
  ASSERT_FALSE(chunks.empty());
  for (const auto& chunk : chunks) {
    // The frontier-only output chunk holds no vectors.
    const auto expected = chunk.serial_no() ? kMinVector : HybridTime::kInvalid;
    ASSERT_EQ(chunk.min_vector_hybrid_time(), expected.ToUint64()) << chunk.ShortDebugString();
  }
}

// A compaction output without vectors, holding only the deletions it keeps, could not hold the
// vectors of other deletions, so a later compaction of the other chunks drops them.
TEST_F(VectorLSMHnswlibTest, CompactionOutputWithoutVectors) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  // A background compaction merges the two latest chunks only.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) = -1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_min_merge_width) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_max_merge_width) = 2;

  auto entries = RandomEntries(kDimensions, 3 * kNumVectors, store_vector_payload());
  TestFrontiers frontiers(entries);
  const auto ids = VectorIds(entries);
  auto entries_of_chunk = [&entries](size_t chunk) {
    auto begin = entries.begin() + chunk * kNumVectors;
    return FloatVectorLSM::InsertEntries(begin, begin + kNumVectors);
  };

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(lsm.Insert(entries_of_chunk(0), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(10),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  vector_index::VectorLSMDeletionList first_chunk_deletions;
  for (size_t i = 0; i != kNumVectors; ++i) {
    first_chunk_deletions.push_back(Deletion(ids[i], HybridTime(12)));
  }
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = first_chunk_deletions }));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  // The mutable chunk could hold the vectors deleted at 12, so the compaction keeps the deletions.
  ASSERT_OK(lsm.Insert(entries_of_chunk(1), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(5),
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  deletions_cutoff_ = HybridTime(30);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  auto chunks = ASSERT_RESULT(LoadAliveManifestChunks(lsm.TEST_GetEnv(), lsm.StorageDir()));
  ASSERT_EQ(chunks.size(), 1);
  ASSERT_NE(chunks[0].serial_no(), 0);
  ASSERT_EQ(chunks[0].min_vector_hybrid_time(), HybridTime::kInvalid.ToUint64());
  ASSERT_NO_FATALS(CheckDeletions(lsm, first_chunk_deletions));
  ASSERT_OK(lsm.Flush(/* wait = */ true));

  // Only the chunk without vectors is left out of the compaction of the two latest chunks.
  const vector_index::VectorLSMDeletionList deletions = {
    Deletion(ids[kNumVectors], HybridTime(40)),
  };
  deletions_cutoff_ = HybridTime(50);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
  ASSERT_OK(lsm.Insert(entries_of_chunk(2), {
    .frontiers = &frontiers,
    .min_vector_hybrid_time = HybridTime(45),
  }));
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_OK(LoggedWaitFor(
      [&lsm] { return lsm.NumImmutableChunks() == 2; }, 30s * kTimeMultiplier,
      "Background compaction"));
  ASSERT_OK(WaitForCompactionsDone(lsm));

  std::set<VectorId> expected(ids.begin() + kNumVectors + 1, ids.end());
  ASSERT_EQ(ASSERT_RESULT(StoredVectorIds(lsm)), expected);
  ASSERT_NO_FATALS(CheckDeletions(lsm, first_chunk_deletions));
  auto lookup = lsm.DeletionsLookup();
  ASSERT_EQ(ASSERT_RESULT(lookup.Find(deletions[0].vector_id)), HybridTime::kInvalid);
}

// A snapshot, or a restore to a time, sets the hybrid time filter of the chunks of a storage from a
// later point. Their deletions above the filter are ignored, since the rows are back, and their
// vectors written above it are dead: search skips them and a compaction removes them. A later
// deletion of a vector whose row is back is found.
TEST_P(VectorLSMTest, HybridTimeFilter) {
  if (!store_vector_payload()) {
    GTEST_SKIP() << "Only payloads have write times";
  }
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 4;
  const HybridTime kFilter(30);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  // Written before and after the filter.
  const auto before = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  const auto after = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  const auto before_ids = VectorIds(before);
  std::unordered_map<std::string, HybridTime> write_times;
  for (const auto& entry : before) {
    write_times[entry.payload.AsSlice().ToBuffer()] = HybridTime(10);
  }
  for (const auto& entry : after) {
    write_times[entry.payload.AsSlice().ToBuffer()] = HybridTime(35);
  }
  write_time_extractor_ = [&write_times](Slice payload) -> Result<HybridTime> {
    auto it = write_times.find(payload.ToBuffer());
    return it != write_times.end() ? it->second : HybridTime::kInvalid;
  };

  TestFrontiers frontiers(before);
  const vector_index::VectorLSMDeletionList deletions = {
    Deletion(before_ids[0], HybridTime(20)),
    Deletion(before_ids[1], HybridTime(40)),
  };
  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    ASSERT_OK(lsm.Insert(before, {
      .frontiers = &frontiers,
      .min_vector_hybrid_time = HybridTime(10),
    }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = deletions }));
    ASSERT_OK(lsm.Insert(after, {
      .frontiers = &frontiers,
      .min_vector_hybrid_time = HybridTime(35),
    }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }

  auto* env = Env::Default();
  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMSetHybridTimeFilter(env, storage_dir, kFilter)));
  // A higher filter keeps the lower one.
  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMSetHybridTimeFilter(
      env, storage_dir, HybridTime(50))));
  for (const auto& chunk : ASSERT_RESULT(LoadAliveManifestChunks(env, storage_dir))) {
    ASSERT_EQ(chunk.hybrid_time_filter(), chunk.serial_no() ? kFilter.ToUint64() : 0)
        << chunk.ShortDebugString();
  }

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  ASSERT_NO_FATALS(CheckDeletions(lsm, { deletions[0] }));
  ASSERT_EQ(ASSERT_RESULT(lsm.DeletionsLookup().Find(before_ids[1])), HybridTime::kInvalid);

  auto search_result = ASSERT_RESULT(lsm.Search(after[0].vector, vector_index::SearchOptions {
    .max_num_results = 2 * kNumVectors,
    .ef = 2 * kNumVectors,
  }));
  std::set<VectorId> found;
  for (const auto& entry : search_result) {
    found.insert(entry.vector_id);
  }
  ASSERT_EQ(found, std::set<VectorId>(before_ids.begin(), before_ids.end()));

  const vector_index::VectorLSMDeletionList later_deletions = {
    Deletion(before_ids[1], HybridTime(60)),
  };
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers, .deletions = later_deletions }));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_NO_FATALS(CheckDeletions(lsm, { deletions[0], later_deletions[0] }));

  // Below the ignored deletion, which the compaction would keep otherwise.
  deletions_cutoff_ = HybridTime(35);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(
      ASSERT_RESULT(StoredVectorIds(lsm)),
      std::set<VectorId>(before_ids.begin() + 1, before_ids.end()));
  ASSERT_NO_FATALS(CheckDeletions(lsm, later_deletions));
  size_t num_deletions = 0;
  for (const auto& index : ASSERT_RESULT(lsm.ManifestIndexes())) {
    num_deletions += index->NumDeletions();
  }
  ASSERT_EQ(num_deletions, later_deletions.size());
  ASSERT_EQ(ASSERT_RESULT(lsm.DeletionsLookup().Find(before_ids[0])), HybridTime::kInvalid);
  for (const auto& chunk : ASSERT_RESULT(LoadAliveManifestChunks(env, storage_dir))) {
    ASSERT_EQ(chunk.hybrid_time_filter(), 0) << chunk.ShortDebugString();
  }
}

// A failure to get the write time of a vector in a chunk with a hybrid time filter fails the search
// and the compaction, rather than dropping or keeping the vector.
TEST_P(VectorLSMTest, HybridTimeFilterWriteTimeFailure) {
  if (!store_vector_payload()) {
    GTEST_SKIP() << "Only payloads have write times";
  }
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumVectors = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  const auto first = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  const auto second = RandomEntries(kDimensions, kNumVectors, store_vector_payload());
  const auto bad_payload = first[0].payload.AsSlice().ToBuffer();
  write_time_extractor_ = [&bad_payload](Slice payload) -> Result<HybridTime> {
    if (payload.ToBuffer() == bad_payload) {
      return STATUS(Corruption, "Bad payload");
    }
    return HybridTime(10);
  };

  TestFrontiers frontiers(first);
  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    for (const auto* entries : { &first, &second }) {
      ASSERT_OK(lsm.Insert(*entries, { .frontiers = &frontiers }));
      ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
      ASSERT_OK(lsm.Flush(/* wait = */ true));
    }
  }
  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMSetHybridTimeFilter(
      Env::Default(), storage_dir, HybridTime(30))));

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));
  ASSERT_NOK(lsm.Search(first[0].vector, vector_index::SearchOptions {
    .max_num_results = 2 * kNumVectors,
    .ef = 2 * kNumVectors,
  }));
  ASSERT_NOK(lsm.Compact(/* wait = */ true));
}

// VectorLSMMetadataModifyChunkFrontiers does the same as ModifyChunkFrontiers for an index that is
// not open, and adds a chunk without a file. It leaves the existing manifest files as they are,
// since a restore calls it on storages hard linked to the files of a snapshot.
TEST_F(VectorLSMHnswlibTest, ModifyChunkFrontiersOfClosedStorage) {
  constexpr size_t kDimensions = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto* env = Env::Default();
  std::string test_dir;
  ASSERT_OK(env->GetTestDirectory(&test_dir));
  const auto storage_dir = JoinPathSegments(
      test_dir, "vector_lsm_test_" + Uuid::Generate().ToString(), "vector_lsm");
  auto open = [this, &storage_dir](FloatVectorLSM& lsm) {
    return OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker = */ {}, storage_dir);
  };
  // Below any vertex id the inserts generate, so the flushed frontier has to move backwards.
  const auto kTarget = VectorId::Nil();
  auto set_target = [&kTarget](storage::UserFrontiers& frontiers) {
    down_cast<TestFrontier&>(frontiers.Smallest()).SetVertexId(kTarget);
    down_cast<TestFrontier&>(frontiers.Largest()).SetVertexId(kTarget);
  };
  auto frontiers_factory = [] { return std::make_unique<TestFrontiers>(); };
  TestFrontiers added_chunk_frontiers;
  added_chunk_frontiers.Largest().SetVertexId(kTarget);

  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMMetadataModifyChunkFrontiers(
      env, JoinPathSegments(test_dir, "no_such_dir"), frontiers_factory, set_target,
      added_chunk_frontiers)));

  size_t num_chunks = 0;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm));
    ASSERT_OK(InsertCube(lsm, kDimensions, kDefaultChunkSize));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    num_chunks = lsm.NumImmutableChunks();
    ASSERT_GT(num_chunks, 0);
    auto flushed = lsm.GetFlushedFrontier();
    ASSERT_TRUE(flushed);
    ASSERT_NE(down_cast<const TestFrontier&>(*flushed).vertex_id(), kTarget);
  }

  std::map<std::string, uint64_t> manifest_sizes;
  for (const auto& file : ASSERT_RESULT(env->GetChildren(storage_dir))) {
    if (file.ends_with(".meta")) {
      manifest_sizes[file] = ASSERT_RESULT(env->GetFileSize(JoinPathSegments(storage_dir, file)));
    }
  }
  ASSERT_FALSE(manifest_sizes.empty());

  ASSERT_TRUE(ASSERT_RESULT(vector_index::VectorLSMMetadataModifyChunkFrontiers(
      env, storage_dir, frontiers_factory, set_target, added_chunk_frontiers)));

  for (const auto& [file, size] : manifest_sizes) {
    ASSERT_EQ(ASSERT_RESULT(env->GetFileSize(JoinPathSegments(storage_dir, file))), size) << file;
  }

  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm));
    auto flushed = lsm.GetFlushedFrontier();
    ASSERT_TRUE(flushed);
    ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).vertex_id(), kTarget);
    ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks + 1);
    VerifyVectorLSM(lsm, kDimensions);
  }

  // A manifest that cannot be loaded is reported, and nothing is written to the storage. An entry
  // whose CRC does not match is corruption when more data follows it.
  ASSERT_OK(WriteStringToFile(
      env, Slice(std::string("\x01\x00\x00\x00" "a" "\x00\x00\x00\x00" "garbage", 16)),
      JoinPathSegments(storage_dir, "999.meta")));
  const auto files_before = ASSERT_RESULT(env->GetChildren(storage_dir));
  ASSERT_FALSE(ASSERT_RESULT(vector_index::VectorLSMMetadataModifyChunkFrontiers(
      env, storage_dir, frontiers_factory, set_target, added_chunk_frontiers)));
  auto files_after = ASSERT_RESULT(env->GetChildren(storage_dir));
  ASSERT_EQ(std::set(files_after.begin(), files_after.end()),
            std::set(files_before.begin(), files_before.end()));
}

// An empty insert, e.g. of rows with NULL vectors, creates a mutable chunk of vectors_per_chunk
// capacity. A larger batch goes to a new chunk, and the frontiers of the empty insert are kept.
TEST_F(VectorLSMHnswlibTest, BatchAboveCapacityOfEmptyChunk) {
  constexpr size_t kDimensions = 8;
  static_assert(GetNumEntriesByDimensions(kDimensions) > 2 * kDefaultChunkSize);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  TestFrontiers frontiers;
  frontiers.Largest().SetVertexId(VectorId::Max());
  ASSERT_OK(lsm.Insert({}, { .frontiers = &frontiers }));

  ASSERT_OK(InsertCube(lsm, kDimensions, GetNumEntriesByDimensions(kDimensions)));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  VerifyVectorLSM(lsm, kDimensions);
  auto flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).vertex_id(), VectorId::Max());
}

void VectorLSMTestBase::TestMultipleChunksSimpleCompaction(
    vector_index::DistanceKind distance_kind) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumEntries = GetNumEntriesByDimensions(kDimensions);
  static_assert(kNumEntries > 2 * kDefaultChunkSize);

  // Turn off background compactions to not interfere with manual compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  constexpr size_t kBlocksPerChunk = 5;
  constexpr size_t kBlockSize = kDefaultChunkSize / kBlocksPerChunk;
  constexpr size_t kNumInserts = (kNumEntries + kBlockSize - 1) / kBlockSize;
  constexpr size_t kExpectedNumChunks = (kNumInserts + kBlocksPerChunk - 1) / kBlocksPerChunk;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize, distance_kind));
  ASSERT_EQ(0, lsm.TEST_NextManifestFileNo());
  ASSERT_OK(InsertCube(lsm, kDimensions, kBlockSize));
  ASSERT_EQ(kNumEntries, inserted_entries_.size());
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_EQ(kExpectedNumChunks - 1, lsm.NumImmutableChunks());
  VerifyVectorLSM(lsm, kDimensions);

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(kExpectedNumChunks, lsm.NumImmutableChunks());
  ASSERT_EQ(1, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  // Compact all files into a single file.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(2, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  auto compacted_idx = kExpectedNumChunks + 1;
  ASSERT_OK(WaitForFiles(lsm, Format("[0.meta, 1.meta, vectorindex_$0]", compacted_idx)));

  // Compact again.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(3, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  ++compacted_idx;
  ASSERT_OK(WaitForFiles(lsm, Format("[0.meta, 1.meta, 2.meta, vectorindex_$0]", compacted_idx)));
}

TEST_P(VectorLSMTest, MultipleChunksSimpleCompaction) {
  TestMultipleChunksSimpleCompaction(vector_index::DistanceKind::kL2Squared);
}

TEST_P(VectorLSMTest, MultipleChunksSimpleCompactionInnerProduct) {
  TestMultipleChunksSimpleCompaction(vector_index::DistanceKind::kInnerProduct);
}

TEST_P(VectorLSMTest, MultipleChunksSimpleCompactionCosine) {
  TestMultipleChunksSimpleCompaction(vector_index::DistanceKind::kCosine);
}

// Chunks written before cosine vectors were normalized keep cosine distance, while the new ones
// use inner product. Search and compaction should handle both, see #37160, also when the flag is
// turned off again. Older binaries, which open every chunk with cosine, should handle them too.
TEST_P(VectorLSMTest, NormalizeCosineVectors) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kBlockSize = kDefaultChunkSize / 4;
  constexpr size_t kNumParts = 4;
  // Cosine and inner product kernels, and the inner product kernels of hnswlib and yb_hnsw, differ
  // in rounding.
  constexpr float kDistanceTolerance = 1e-6;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  inserted_entries_ = CubeInsertEntries(kDimensions, store_vector_payload());
  std::string storage_dir;
  size_t num_inserted_parts = 0;
  auto open = [&](FloatVectorLSM& lsm, std::optional<NormalizeVectors> normalize) {
    normalize_vectors_ = normalize;
    return OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kCosine, {}, storage_dir);
  };
  // Opens the LSM, inserts the next part of the vectors, flushes them and returns the number of
  // marked chunks, see VectorLSMChunkPB::vectors_normalized.
  auto insert_part = [&](
      FloatVectorLSM& lsm, std::optional<NormalizeVectors> normalize) -> Result<size_t> {
    RETURN_NOT_OK(open(lsm, normalize));
    storage_dir = lsm.StorageDir();
    const auto part_size = inserted_entries_.size() / kNumParts;
    const auto begin = num_inserted_parts * part_size;
    const auto end = ++num_inserted_parts == kNumParts ? inserted_entries_.size()
                                                       : begin + part_size;
    RETURN_NOT_OK(InsertEntryRange(lsm, begin, end, kBlockSize));
    RETURN_NOT_OK(lsm.Flush(/* wait = */ true));
    return NumNormalizedChunks(storage_dir);
  };

  // Older binary.
  {
    FloatVectorLSM lsm;
    ASSERT_EQ(ASSERT_RESULT(insert_part(lsm, std::nullopt)), 0);
  }
  // The flag is off.
  {
    FloatVectorLSM lsm;
    ASSERT_EQ(ASSERT_RESULT(insert_part(lsm, NormalizeVectors::kFalse)), 0);
  }
  // Normalizing marks every new chunk.
  size_t marked_chunks;
  {
    FloatVectorLSM lsm;
    const auto old_chunks = ASSERT_RESULT(NumChunks(storage_dir));
    marked_chunks = ASSERT_RESULT(insert_part(lsm, NormalizeVectors::kTrue));
    ASSERT_EQ(marked_chunks, ASSERT_RESULT(NumChunks(storage_dir)) - old_chunks);
    ASSERT_GT(marked_chunks, 0);
  }
  // The flag is off again: new chunks are not marked, marked chunks keep inner product.
  {
    FloatVectorLSM lsm;
    ASSERT_EQ(ASSERT_RESULT(insert_part(lsm, NormalizeVectors::kFalse)), marked_chunks);
    ASSERT_EQ(num_inserted_parts, kNumParts);
    VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);

    // The compacted chunk mixes normalized and other vectors.
    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_EQ(1, lsm.NumImmutableChunks());
    ASSERT_EQ(ASSERT_RESULT(NumNormalizedChunks(storage_dir)), 0);
    VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);
  }
  // The flag is on again: compaction normalizes the mixed chunk.
  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm, NormalizeVectors::kTrue));
    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_EQ(ASSERT_RESULT(NumNormalizedChunks(storage_dir)), 1);
  }
  // Rollback: an older binary opens the marked chunk with cosine.
  {
    FloatVectorLSM lsm;
    ASSERT_OK(open(lsm, std::nullopt));
    VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);
    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_EQ(ASSERT_RESULT(NumNormalizedChunks(storage_dir)), 0);
    VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);
  }
  // Upgrade again.
  FloatVectorLSM lsm;
  ASSERT_OK(open(lsm, NormalizeVectors::kTrue));
  VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(ASSERT_RESULT(NumNormalizedChunks(storage_dir)), 1);
  VerifyVectorLSM(lsm, kDimensions, kDistanceTolerance);
}

// The purpose of this test is to make sure compaction works fine if all chunks got
// filtered out during the compaction, https://github.com/yugabyte/yugabyte-db/issues/29016.
TEST_P(VectorLSMTest, AllVectorsRemovalCompaction) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumEntries = GetNumEntriesByDimensions(kDimensions);

  // Turn off background compactions to not interfere with manual compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  // Discard all vectors on compaction.
  SetMergeFilter(storage::FilterDecision::kDiscard);

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_OK(InsertCube(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_EQ(kNumEntries, inserted_entries_.size());
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(1, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  // Compact single file into a single file.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(2, lsm.TEST_NextManifestFileNo());

  ASSERT_OK(WaitForFiles(lsm, "[0.meta, 1.meta]"));

  // Verify results.
  inserted_entries_.clear();
  VerifyVectorLSM(lsm, kDimensions);

  // Make sure further writes work fine.
  SetMergeFilter(storage::FilterDecision::kKeep);
  ASSERT_OK(InsertCube(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_EQ(kNumEntries, inserted_entries_.size());
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_EQ(2, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);
  ASSERT_STR_EQ(AsString(ASSERT_RESULT(GetFiles(lsm))), "[0.meta, 1.meta, vectorindex_2]");

  // Make sure further compaction works fine.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(3, lsm.TEST_NextManifestFileNo());
  VerifyVectorLSM(lsm, kDimensions);

  ASSERT_OK(WaitForFiles(lsm, "[0.meta, 1.meta, 2.meta, vectorindex_3]"));
}

// A compacted chunk can outlive the compaction's cleanup of obsolete files, e.g. while the flush
// task that saved it, or a search, still holds it. Its file must still be deleted once the last
// reference is dropped (#35064).
TEST_P(VectorLSMTest, ChunkReleasedAfterCompactionCleanupIsDeleted) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumEntries = GetNumEntriesByDimensions(kDimensions);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_OK(InsertCube(lsm, kDimensions, 2 * kNumEntries));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  // Hold the flush task, and so its reference to the flushed chunk, until the compaction below
  // has completed, including its cleanup.
  CountDownLatch release_flush_task{1};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSM::DoFlush:AfterSaveChunk",
      [&release_flush_task](void*) { release_flush_task.Wait(); });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point, &release_flush_task] {
    release_flush_task.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_STR_EQ(
      AsString(ASSERT_RESULT(GetFiles(lsm))), "[0.meta, 1.meta, vectorindex_1, vectorindex_2]");

  release_flush_task.CountDown();
  ASSERT_OK(WaitForFiles(lsm, "[0.meta, 1.meta, vectorindex_2]"));
  VerifyVectorLSM(lsm, kDimensions);
}

// The flush task still holds its chunk after the chunk has left the updates queue, so it can drop
// a compacted chunk after the VectorLSM has been shut down and destroyed. That must not touch the
// destroyed VectorLSM.
TEST_P(VectorLSMTest, ChunkReleasedAfterVectorLSMDestroyed) {
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumEntries = GetNumEntriesByDimensions(kDimensions);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  CountDownLatch release_flush_task{1};
  CountDownLatch file_released{1};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSM::DoFlush:AfterSaveChunk",
      [&release_flush_task](void*) { release_flush_task.Wait(); });
  sync_point->SetCallBack(
      "VectorLSM::ObsoleteFileReleased", [&file_released](void*) { file_released.CountDown(); });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point, &release_flush_task] {
    release_flush_task.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, 2 * kNumEntries));
    storage_dir = lsm.StorageDir();
    ASSERT_OK(InsertCube(lsm, kDimensions, 2 * kNumEntries));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
    ASSERT_OK(lsm.Compact(/* wait = */ true));
    ASSERT_STR_EQ(
        AsString(ASSERT_RESULT(GetFiles(lsm))), "[0.meta, 1.meta, vectorindex_1, vectorindex_2]");
  }

  release_flush_task.CountDown();
  ASSERT_TRUE(file_released.WaitFor(30s * kTimeMultiplier))
      << "The flush task did not release the compacted chunk";
  // Left on disk, the VectorLSM that would delete it is gone.
  ASSERT_TRUE(Env::Default()->FileExists(JoinPathSegments(storage_dir, "vectorindex_1")));
}

TEST_P(VectorLSMTest, BackgroundCompactionSizeAmp) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumChunks  = 6;

  // Make sure background compaction are turned on.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;

  // Turn off compactions by size ratio to not interfere with compactions by size amp.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_percent) = -100;

  // Ensure background compaction flags.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) =
      narrow_cast<int32_t>(kNumChunks / 2);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) =
      narrow_cast<int32_t>((kNumChunks - 1) * 100);

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  for (size_t n = 0; n < kNumChunks; ++n) {
    // Check files right before the background compaction would trigger.
    if (n == kNumChunks - 1) {
      std::stringstream expected_files;
      expected_files << "0.meta";
      for (size_t i = 1; i <= n; ++i) { expected_files << ", vectorindex_" << i; }
      const auto files = AsString(ASSERT_RESULT(GetFiles(lsm)));
      ASSERT_STR_EQ(files, Format("[$0]", expected_files.str()));
    }

    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, 10));
  }

  ASSERT_OK(WaitForCompactionsDone(lsm));

  auto last_chunk_id = kNumChunks + 1;
  ASSERT_OK(WaitForFiles(lsm, Format("[0.meta, vectorindex_$0]", last_chunk_id)));

  // Trigger background compaction on the same size. At this point there's one big chunk which
  // is approximately equal to the size of six random chunks. So, inserting six more chunks
  // should trigger next background compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) = 100;
  for (size_t n = 0; n < kNumChunks; ++n) {
    // Check files right before the background compaction would trigger.
    if (n == kNumChunks - 1) {
      std::stringstream expected_files;
      expected_files << "0.meta, " << "vectorindex_" << last_chunk_id;
      for (size_t i = 1; i <= n; ++i) { expected_files << ", vectorindex_" << last_chunk_id + i; }
      const auto files = AsString(ASSERT_RESULT(GetFiles(lsm)));
      ASSERT_STR_EQ(files, Format("[$0]", expected_files.str()));
    }

    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, 10));
  }

  ASSERT_OK(WaitForCompactionsDone(lsm));

  last_chunk_id += kNumChunks + 1;
  ASSERT_OK(WaitForFiles(lsm, Format("[0.meta, vectorindex_$0]", last_chunk_id)));
}

// Guards against a VectorLSM shutdown deadlock: when shutdown began while a background compaction
// was scheduling merge sub-tasks, the allocated-but-not-yet-executed batch was dropped without
// releasing its reserved capacity, so the merge registry's allocated task counter never returned to
// zero and CompleteShutdown() spun forever waiting for it.
TEST_P(VectorLSMTest, ShutdownDuringBackgroundMerge) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumChunks = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
  // One vector per merge sub-task, so the merge reliably fans out into the thread-pool path.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 1;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  for (size_t n = 0; n < kNumChunks; ++n) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, 10));
  }

  // Begin shutdown from the sync point callback, i.e. exactly when the background merge has a batch
  // of sub-tasks allocated but not yet executed -- the window that used to leak their reserved
  // capacity.
  CountDownLatch shutdown_started{1};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSM::DoMergeWithThreadPool:AfterAllocate",
      [&lsm, &shutdown_started](void*) {
        lsm.StartShutdown();
        shutdown_started.CountDown();
      });
  sync_point->EnableProcessing();

  ASSERT_OK(lsm.Compact(/* wait = */ false));
  ASSERT_TRUE(shutdown_started.WaitFor(30s * kTimeMultiplier))
      << "Background merge did not allocate sub-tasks and start shutdown";

  // With the bug, CompleteShutdown() spins forever waiting for the leaked merge tasks; the test
  // then fails via the harness test timeout (run with --test-timeout-sec). With the fix it returns
  // promptly.
  lsm.CompleteShutdown();
}

// The save of a flushed chunk schedules a compaction after the chunk left the updates queue, so
// CompleteShutdown must wait for it (#35556).
TEST_F(VectorLSMHnswlibTest, ShutdownWaitsForChunkSave) {
  constexpr size_t kDimensions = 4;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  CountDownLatch save_blocked(1);
  CountDownLatch release_save(1);
  CountDownLatch shutdown_done(1);
  // Declared before the scope exit, so the save is released before the threads are joined.
  ThreadHolder threads;
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSM::UpdateManifest:BeforeScheduleCompaction",
      [&save_blocked, &release_save](void*) {
        save_blocked.CountDown();
        release_save.Wait();
      });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point, &release_save] {
    release_save.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, 10));
  ASSERT_TRUE(save_blocked.WaitFor(30s * kTimeMultiplier)) << "Save did not reach the sync point";

  threads.AddThreadFunctor([&lsm, &shutdown_done] {
    lsm.StartShutdown();
    lsm.CompleteShutdown();
    shutdown_done.CountDown();
  });
  ASSERT_FALSE(shutdown_done.WaitFor(100ms)) << "CompleteShutdown did not wait for the save";

  release_save.CountDown();
  ASSERT_TRUE(shutdown_done.WaitFor(30s * kTimeMultiplier))
      << "CompleteShutdown did not return after the save was released";
}

// CreateSplitChildTablet flushes vector indexes with Flush(wait=false) then WaitForFlush().
// An Insert that starts after DoFlush clears mutable_chunk_ must still be visible to that wait,
// otherwise the split "sync" flush is not an insert barrier and a later CompleteShutdown can
// block on the leftover tasks (#32400).
TEST_F(VectorLSMHnswlibTest, SplitFlushIsInsertBarrier) {
  constexpr size_t kDimensions = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 1;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk = */ 1024));
  // Seed a mutable chunk so Flush() takes the DoFlush path. Drain it first so Run:Begin below
  // only parks the insert injected after DoFlush.
  ASSERT_OK(InsertRandom(lsm, kDimensions, /* num_entries = */ 1));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  CountDownLatch in_insert{1};
  CountDownLatch release_insert{1};
  ThreadHolder threads;
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSMInsertTask::Run:Begin",
      [&in_insert, &release_insert](void*) {
        in_insert.CountDown();
        release_insert.Wait();
      });
  // Same sequence as Tablet::Flush(kSync) / CreateSplitChildTablet: Flush(wait=false) then
  // WaitForFlush(). Inject the racing insert after DoFlush clears mutable_chunk_, and do not
  // let Flush return until that insert is parked - otherwise WaitForFlush can win the race
  // before Insert() has registered.
  sync_point->SetCallBack(
      "VectorLSM::Flush:AfterDoFlush",
      [&lsm, &threads, &in_insert, store_payload = store_vector_payload()](void*) {
        threads.AddThreadFunctor([&lsm, store_payload] {
          auto entries = RandomEntries(kDimensions, /* num_entries = */ 1, store_payload);
          TestFrontiers frontiers(entries);
          CHECK_OK(lsm.Insert(entries, { .frontiers = &frontiers }));
        });
        CHECK(in_insert.WaitFor(30s * kTimeMultiplier))
            << "Post-DoFlush insert did not reach Run()";
      });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point, &release_insert] {
    release_insert.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  ASSERT_OK(lsm.Flush(/* wait = */ false));
  ASSERT_TRUE(lsm.TEST_HasBackgroundInserts());

  CountDownLatch wait_flush_done{1};
  Status wait_status = STATUS(IllegalState, "WaitForFlush did not run");
  threads.AddThreadFunctor([&lsm, &wait_status, &wait_flush_done] {
    wait_status = lsm.WaitForFlush();
    wait_flush_done.CountDown();
  });

  ASSERT_FALSE(wait_flush_done.WaitFor(1s * kTimeMultiplier))
      << "WaitForFlush returned while a post-DoFlush insert is still running; "
         "CreateSplitChildTablet Flush(kSync) is not an insert barrier";
  ASSERT_TRUE(lsm.TEST_HasBackgroundInserts());

  release_insert.CountDown();
  ASSERT_TRUE(wait_flush_done.WaitFor(30s * kTimeMultiplier))
      << "WaitForFlush did not return after the post-DoFlush insert was released";
  ASSERT_OK(wait_status);
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  // CreateSplitChildTablet issues a second vector Flush so the leftover chunk reaches the
  // manifest before CreateCheckpoint.
  ASSERT_OK(lsm.Flush(/* wait = */ true));
  ASSERT_GE(lsm.NumSavedImmutableChunks(), 2);
}

// Reproduces a race in VectorLSMInsertRegistryBase::ExecuteTasks: tasks used to be enqueued
// before being moved from the caller's stack-local list to active_tasks_, so a task completing
// within that window unlinked itself from the local list from a worker thread. The sync point
// sleep widens the window; such tasks reach TaskDone with active_tasks_ empty, tripping its
// DCHECK. Concurrent batches also let TSAN catch an unsynchronized read of a spliced task's
// successor in ExecuteTasks.
TEST_P(VectorLSMTest, InsertTaskRegistrationRace) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kBatchSize = 16;
  constexpr size_t kBatches = 20;
  constexpr size_t kNumThreads = 8;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 1;

  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorLSMInsertRegistryBase::ExecuteTasks:Enqueued",
      [](void*) { std::this_thread::sleep_for(10ms * kTimeMultiplier); });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk = */ 1024));

  ThreadHolder threads;
  for (size_t i = 0; i != kNumThreads; ++i) {
    threads.AddThreadFunctor([&lsm, store_payload = store_vector_payload()] {
      for (size_t batch = 0; batch != kBatches; ++batch) {
        auto entries = RandomEntries(kDimensions, kBatchSize, store_payload);
        TestFrontiers frontiers(entries);
        ASSERT_OK(lsm.Insert(entries, { .frontiers = &frontiers }));
      }
    });
  }
  threads.JoinAll();

  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
}

void VectorLSMTestBase::TestBackgroundCompactionSizeRatio(bool test_metrics) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumLargeChunks = 2;
  constexpr size_t kNumSmallChunks = 6;
  constexpr size_t kNumMinChunks = 2;
  constexpr size_t kNumChunks = kNumLargeChunks + kNumSmallChunks + kNumMinChunks;
  constexpr size_t kMinChunkNumVectors = 1;
  constexpr size_t kSmallChunkNumVectors = 9 * kMinChunkNumVectors;
  constexpr size_t kMediumChunkNumVectors = 8 * kSmallChunkNumVectors;
  constexpr size_t kLargeChunkNumVectors = 4 * kMediumChunkNumVectors;
  constexpr size_t kChunkSize = 1 + kLargeChunkNumVectors; // To trigger explicit flush.

  // Turn background compaction off to prepare files.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  // Turn off compactions by size amp to not interfere with compactions by size ratio.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) = -1;

  // Ensure background compaction flags.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_always_include_size_threshold) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) =
      narrow_cast<int32_t>(kNumChunks / 2);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_min_merge_width) =
      kNumMinChunks + 1;

  // Round up to the nearest tens (e.g. 1.33 => 40%).
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_percent) =
      -100 + 10 * static_cast<int>(
          std::ceil((10.0 * kMediumChunkNumVectors) / (kNumSmallChunks * kSmallChunkNumVectors)));

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kChunkSize));

  // Keep chunks initial tree.
  std::vector<size_t> num_vectors_by_file;
  num_vectors_by_file.reserve(kNumChunks);
  for (size_t i = 0; i < kNumChunks; ++i) {
    num_vectors_by_file.push_back(
      i == 0 ? kLargeChunkNumVectors :
          i == 1 ? kMediumChunkNumVectors :
              i < (kNumChunks - kNumMinChunks) ? kSmallChunkNumVectors : kMinChunkNumVectors);
  }

  // Write all chunks except the last one to use it as a compaction trigger.
  std::stringstream expected_files;
  expected_files << "0.meta";
  for (size_t i = 1; i < num_vectors_by_file.size(); ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, num_vectors_by_file[i - 1]));
    expected_files << ", vectorindex_" << i;
  }

  // Make sure chunks are expected.
  auto files = AsString(ASSERT_RESULT(GetFiles(lsm)));
  ASSERT_STR_EQ(files, Format("[$0]", expected_files.str()));

  if (test_metrics) {
    ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), 0);
    ASSERT_EQ(lsm.metrics().compact_read_bytes->value(), 0);
  }

  // Insert the last min chunk to trigger background compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, num_vectors_by_file[kNumChunks - 1]));
  ASSERT_OK(WaitForCompactionsDone(lsm));

  // Background compaction won't consider min chunks because min merge width is greater than the
  // number of min chunks. And the most earliest chunk doesn't meet the criteria of size ratio
  // as it is too large. So, it is expected to end up with 1 large chunk, 2 min chunks and 1 new
  // compacted chunk.
  if (test_metrics) {
    // The write metric should be incremented by the size of the new chunk created by compaction.
    ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), lsm.TEST_LatestChunkSize());
    ASSERT_GT(lsm.metrics().compact_read_bytes->value(), 0);
  } else {
    // Check expected files after the compaction.
    expected_files.str({});
    expected_files << "0.meta, vectorindex_1";
    for (size_t n = kNumChunks - kNumMinChunks + 1; n <= kNumChunks + 1; ++n) {
      expected_files << ", vectorindex_" << n;
    }
    ASSERT_OK(WaitForFiles(lsm, Format("[$0]", expected_files.str())));
  }
}

TEST_P(VectorLSMTest, BackgroundCompactionSizeRatio) {
  TestBackgroundCompactionSizeRatio(/* test_metrics= */ false);
}

// Verify metrics for background compaction leaving some chunks uncompacted.
TEST_P(VectorLSMTest, BackgroundCompactionSizeRatioMetrics) {
  TestBackgroundCompactionSizeRatio(/* test_metrics= */ true);
}

TEST_P(VectorLSMTest, CompactionCancelOnShutdown) {
  constexpr size_t kDimensions = 9;
  constexpr size_t kChunkSize  = 2 * kDefaultChunkSize;
  static_assert(GetNumEntriesByDimensions(kDimensions) > 2 * kChunkSize);

  FloatVectorLSM lsm;
  ASSERT_OK(InitVectorLSM(lsm, kDimensions, kChunkSize));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_GT(lsm.NumImmutableChunks(), 1);

  // Pause Vector LSM compactions.
  const auto merge_timeout = 5s * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(vector_index::TEST_sleep_on_merged_chunk_populated) = merge_timeout;

  // Spawn a separate thread and start shutting down
  ThreadHolder threads;
  threads.AddThreadFunctor([&lsm, merge_timeout] {
    SleepFor(merge_timeout / 2);

    // Compaction should be already started by this time (and paused).
    lsm.StartShutdown();
  });

  auto status = lsm.Compact(/* wait = */ true);
  ASSERT_TRUE(status.IsShutdownInProgress()) << status;
}

// Verify metrics for manual compaction of empty, single and multiple chunk/s.
TEST_P(VectorLSMTest, SimpleCompactionMetrics) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumEntriesPerChunk = 32;
  static_assert(kNumEntriesPerChunk <= kDefaultChunkSize);

  // Turn off background compactions to not interfere with manual compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_EQ(0, lsm.TEST_NextManifestFileNo());
  ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), 0);
  ASSERT_EQ(lsm.metrics().compact_read_bytes->value(), 0);
  ASSERT_EQ(lsm.metrics().flush_write_bytes->value(), 0);
  ASSERT_EQ(lsm.metrics().flush_us->TotalCount(), 0);
  ASSERT_EQ(lsm.metrics().compact_us->TotalCount(), 0);

  // Empty compaction, write metric remains unchanged. No chunks are compacted, so the compaction
  // time metric must not be recorded.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), 0);
  ASSERT_EQ(lsm.metrics().compact_read_bytes->value(), 0);
  ASSERT_EQ(lsm.metrics().compact_us->TotalCount(), 0);

  // Insert 1 batch of entries to create 1 chunk file.
  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumEntriesPerChunk));
  ASSERT_EQ(kNumEntriesPerChunk, inserted_entries_.size());
  ASSERT_EQ(1, lsm.NumImmutableChunks());

  // Flushing the chunk to disk must record a flush and bump the flush write metric by its size.
  // Track cumulative flush bytes; compaction writes go through a separate path and must not count.
  auto flush_writes = lsm.TEST_LatestChunkSize();
  ASSERT_EQ(lsm.metrics().flush_write_bytes->value(), flush_writes);
  ASSERT_EQ(lsm.metrics().flush_us->TotalCount(), 1);

  // Compact single file into a single file, write metric increases by size of new chunk file.
  // The single input chunk is read during compaction.
  auto compaction_reads = lsm.TEST_LatestChunkSize();
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  auto compaction_writes = lsm.TEST_LatestChunkSize();
  ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), compaction_writes);
  ASSERT_EQ(lsm.metrics().compact_read_bytes->value(), compaction_reads);
  // A non-empty compaction must record exactly one compaction time sample. The compaction wrote a
  // new chunk via its own path, so the flush write metric must be unchanged.
  ASSERT_EQ(lsm.metrics().compact_us->TotalCount(), 1);
  ASSERT_EQ(lsm.metrics().flush_write_bytes->value(), flush_writes);

  // Insert 5 more batches for a total of 6 chunk files.
  // Track input sizes: the compacted chunk from the 1st compaction is now an input to the 2nd.
  constexpr size_t kNumChunks = 6;
  compaction_reads += compaction_writes;
  for (size_t i = 1; i < kNumChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumEntriesPerChunk));
    ASSERT_EQ(kNumEntriesPerChunk, inserted_entries_.size());
    const auto latest_chunk_size = lsm.TEST_LatestChunkSize();
    compaction_reads += latest_chunk_size;
    flush_writes += latest_chunk_size;
  }
  ASSERT_EQ(kNumChunks, lsm.NumImmutableChunks());

  // Each flushed chunk (the initial one plus the kNumChunks - 1 just inserted) is recorded, and the
  // flush write metric accounts for every flushed chunk file.
  ASSERT_EQ(lsm.metrics().flush_us->TotalCount(), kNumChunks);
  ASSERT_EQ(lsm.metrics().flush_write_bytes->value(), flush_writes);

  // Compact all files into a single file.
  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  compaction_writes += lsm.TEST_LatestChunkSize();
  ASSERT_EQ(lsm.metrics().compact_write_bytes->value(), compaction_writes);
  ASSERT_EQ(lsm.metrics().compact_read_bytes->value(), compaction_reads);
  // The second non-empty compaction adds another compaction time sample.
  ASSERT_EQ(lsm.metrics().compact_us->TotalCount(), 2);
}

TEST_P(VectorLSMTest, ChunkedCompactionRespectsMemStoreLimit) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 4;
  constexpr size_t kMemStoreLimitMb = 1;

  ChunkedCompactionHelper compaction(*this);
  ASSERT_OK(compaction.Run(kDimensions, kNumInputChunks, kMemStoreLimitMb));

  const auto manifest_chunks =
      ASSERT_RESULT(LoadAliveManifestChunks(Env::Default(), compaction.storage_dir));
  ASSERT_EQ(compaction.expected_output_chunks, manifest_chunks.size());

  // Each output chunk's order_no is the latest input chunk that contributed vectors to it.
  const auto expected_output_order_no = [&](size_t output_chunk_index) {
    const size_t batch_last_vector_index = std::min(
        (output_chunk_index + 1) * compaction.max_vectors_per_compaction_chunk,
        compaction.total_vectors) - 1;
    return batch_last_vector_index / compaction.vectors_per_input_chunk;
  };
  for (size_t i = 0; i < manifest_chunks.size(); ++i) {
    const auto& chunk = manifest_chunks[i];
    ASSERT_EQ(expected_output_order_no(i), chunk.order_no());
    ASSERT_LT(chunk.order_no(), kNumInputChunks);
    ASSERT_GT(chunk.serial_no(), 0u);
  }
  for (size_t i = 1; i < manifest_chunks.size(); ++i) {
    ASSERT_LE(manifest_chunks[i - 1].order_no(), manifest_chunks[i].order_no());
  }
}

// A compaction that fails after saving some of its output chunks must delete their files: they
// never reach the manifest, so nothing else would.
TEST_P(VectorLSMTest, FailedCompactionDeletesSavedOutputFiles) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 2;
  constexpr size_t kMemStoreLimitMb = 1;
  const std::string kChunkFilePrefix = "vectorindex_";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = kMemStoreLimitMb;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  // Each input chunk holds one output chunk's worth of vectors, so the merge saves several.
  const auto vectors_per_input_chunk = lsm.EstimateNumVectorsForBytes(kMemStoreLimitMb * 1_MB);
  ASSERT_GT(vectors_per_input_chunk, 0);
  for (size_t i = 0; i != kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  }

  // Fail the merge right before it saves its second output chunk. This stands for a non-shutdown
  // failure such as an IO error. ShutdownInProgress is used only because any other status is a
  // DFATAL in CompactionTask::Run, and the LSM here is not shutting down.
  std::atomic<size_t> num_saves{0};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("VectorLSM::Merger::Merge:BeforeSave", [&num_saves](void* arg) {
    if (++num_saves == 2) {
      *static_cast<Status*>(arg) = STATUS(ShutdownInProgress, "Injected merge failure");
    }
  });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  auto status = lsm.Compact(/* wait = */ true);
  ASSERT_TRUE(status.IsShutdownInProgress()) << status;
  ASSERT_EQ(num_saves.load(), 2);
  // The failure affects only the output: the input chunks are still there.
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumInputChunks);

  // Releasing the failed compaction's chunks removes their files.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    std::unordered_set<uint64_t> manifest_serial_nos;
    for (const auto& chunk : VERIFY_RESULT(
             LoadAliveManifestChunks(lsm.TEST_GetEnv(), lsm.StorageDir()))) {
      manifest_serial_nos.insert(chunk.serial_no());
    }
    auto files = VERIFY_RESULT(
        vector_index::ListVectorLSMFiles(lsm.TEST_GetEnv(), lsm.StorageDir()));
    for (const auto& file : files.manifest_and_chunk_files) {
      if (file.starts_with(kChunkFilePrefix) &&
          !manifest_serial_nos.contains(std::stoull(file.substr(kChunkFilePrefix.size())))) {
        LOG(INFO) << "Chunk file not in the manifest: " << file;
        return false;
      }
    }
    return true;
  }, 10s * kTimeMultiplier, "Only manifest chunks left on disk"));
}

// Same chunk-splitting behavior as ChunkedCompactionRespectsMemStoreLimit, but the byte budget
// comes from a percentage of the vector index block cache capacity.
TEST_P(VectorLSMTest, ChunkedCompactionRespectsBlockCachePercentage) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 4;
  // Test block cache is 8MB. The percentage only scales the per-chunk vector budget, so a smaller
  // one keeps the same number of output chunks with fewer inserts, fitting the sanitizer timeout.
  constexpr uint32_t kBlockCachePercentage = RegularBuildVsSanitizers<uint32_t>(13, 4);

  ChunkedCompactionHelper compaction(*this);
  ASSERT_OK(compaction.RunWithBlockCachePercentage(
      kDimensions, kNumInputChunks, kBlockCachePercentage));
  ASSERT_GT(compaction.expected_output_chunks, 1);

  const auto manifest_chunks =
      ASSERT_RESULT(LoadAliveManifestChunks(Env::Default(), compaction.storage_dir));
  ASSERT_EQ(compaction.expected_output_chunks, manifest_chunks.size());
}

TEST_P(VectorLSMTest, ConcurrentCompactionsDisableBlockCachePercentage) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 4;
  constexpr uint32_t kBlockCachePercentage = 13;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = kBlockCachePercentage;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = 2;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  const size_t percentage_limit_bytes =
      block_cache_->capacity() * kBlockCachePercentage / 100;
  const size_t max_vectors_with_percentage =
      lsm.EstimateNumVectorsForBytes(percentage_limit_bytes);
  ASSERT_GT(max_vectors_with_percentage, 0);
  const size_t vectors_per_input_chunk =
      max_vectors_with_percentage + std::max<size_t>(max_vectors_with_percentage / 4, 1);

  for (size_t i = 0; i < kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  }
  ASSERT_EQ(kNumInputChunks, lsm.NumImmutableChunks());

  ASSERT_OK(lsm.Compact(/* wait = */ true));

  // With the percentage disabled and no absolute MB limit, compaction produces one output chunk.
  ASSERT_EQ(1, lsm.NumImmutableChunks());
}

// Absolute MB limit wins over the percentage-of-cache limit when both are set.
TEST_P(VectorLSMTest, MemStoreSizeMbOverridesBlockCachePercentage) {
  constexpr size_t kDimensions = 16;
  // Two chunks suffice for multiple output chunks; more exceed the test timeout under TSAN.
  constexpr size_t kNumInputChunks = 2;
  constexpr size_t kMemStoreLimitMb = 1;
  // 100% of the 8MB test cache would allow ~8x more vectors per chunk than the 1MB absolute limit.
  constexpr uint32_t kBlockCachePercentage = 100;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = kMemStoreLimitMb;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = kBlockCachePercentage;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  const size_t cache_capacity = block_cache_->capacity();
  ASSERT_EQ(
      kMemStoreLimitMb * 1_MB,
      TEST_GetCompactionChunkMaxMemStoreBytes(cache_capacity));
  ASSERT_LT(
      TEST_GetCompactionChunkMaxMemStoreBytes(cache_capacity),
      cache_capacity * kBlockCachePercentage / 100);

  const size_t max_vectors_per_chunk =
      lsm.EstimateNumVectorsForBytes(kMemStoreLimitMb * 1_MB);
  ASSERT_GT(max_vectors_per_chunk, 0);
  const size_t vectors_per_input_chunk =
      max_vectors_per_chunk + std::max<size_t>(max_vectors_per_chunk / 4, 1);

  for (size_t i = 0; i < kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  }
  ASSERT_EQ(kNumInputChunks, lsm.NumImmutableChunks());

  ASSERT_OK(lsm.Compact(/* wait = */ true));

  const size_t total_vectors = vectors_per_input_chunk * kNumInputChunks;
  const size_t expected_output_chunks = ceil_div(total_vectors, max_vectors_per_chunk);
  ASSERT_EQ(expected_output_chunks, lsm.NumImmutableChunks());
  ASSERT_GT(expected_output_chunks, 1);
}

// Runs `action` and returns the capacity of every vector index it asked a backend to reserve,
// before any rounding by the backend.
Result<std::vector<size_t>> CollectReservedCapacities(const std::function<Status()>& action) {
  std::mutex capacities_mutex;
  std::vector<size_t> capacities;
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "VectorIndex::Reserve:NumVectors",
      [&capacities_mutex, &capacities](void* arg) {
        std::lock_guard lock(capacities_mutex);
        capacities.push_back(*static_cast<size_t*>(arg));
      });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  RETURN_NOT_OK(action());

  std::lock_guard lock(capacities_mutex);
  return capacities;
}

// Compacts `lsm` and returns the capacity of every index the compaction reserved. When the input
// runs out exactly at a chunk boundary this includes one index that receives no vectors and is
// discarded.
Result<std::vector<size_t>> CompactAndCollectReservedCapacities(FloatVectorLSM& lsm) {
  return CollectReservedCapacities([&lsm] { return lsm.Compact(/* wait = */ true); });
}

// Chunked compaction sizes every output chunk from its mem-store budget, but VectorLSM raised
// that number to vector_index_initial_chunk_size when it created the index. The output chunk
// *count* stays correct either way, which is why the other chunked compaction tests do not catch
// it.
TEST_P(VectorLSMTest, CompactionChunkCapacityRespectsMemStoreLimit) {
  constexpr size_t kDimensions = 1024;
  // Must allow more vectors than the mem-store budget does, otherwise the test is vacuous.
  constexpr size_t kVectorsPerChunk = 2048;
  constexpr size_t kMemStoreLimitMb = 1;
  constexpr size_t kNumInputChunks = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = kMemStoreLimitMb;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kVectorsPerChunk));

  const size_t max_vectors_per_output_chunk =
      lsm.EstimateNumVectorsForBytes(kMemStoreLimitMb * 1_MB);
  ASSERT_GT(max_vectors_per_output_chunk, 0);
  ASSERT_LT(max_vectors_per_output_chunk, kVectorsPerChunk);

  const size_t vectors_per_input_chunk =
      max_vectors_per_output_chunk + std::max<size_t>(max_vectors_per_output_chunk / 4, 1);
  for (size_t i = 0; i < kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  }
  ASSERT_EQ(kNumInputChunks, lsm.NumImmutableChunks());

  auto capacities = ASSERT_RESULT(CompactAndCollectReservedCapacities(lsm));
  ASSERT_FALSE(capacities.empty()) << "Compaction created no output chunk";
  LOG(INFO) << "Compaction output chunk capacities: " << AsString(capacities)
            << ", mem-store budget allows " << max_vectors_per_output_chunk << " vectors";
  // Every index is sized by the budget, not raised to vector_index_initial_chunk_size.
  for (auto capacity : capacities) {
    ASSERT_EQ(capacity, max_vectors_per_output_chunk);
  }
}

// An output chunk that starts in the middle of an input chunk gets that chunk's frontiers without
// the fields whose merge is not idempotent: the previous output already has them.
TEST_P(VectorLSMTest, CompactionSplitInputChunkFrontiers) {
  constexpr size_t kDimensions = 1024;
  constexpr size_t kVectorsPerChunk = 2048;
  constexpr size_t kMemStoreLimitMb = 1;
  const std::string kNames = "abcd";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = kMemStoreLimitMb;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kVectorsPerChunk));

  const size_t max_vectors_per_output_chunk =
      lsm.EstimateNumVectorsForBytes(kMemStoreLimitMb * 1_MB);
  ASSERT_GT(max_vectors_per_output_chunk, 0);
  // Not a multiple of the output chunk size, so the outputs end in the middle of input chunks.
  const size_t vectors_per_input_chunk =
      max_vectors_per_output_chunk + std::max<size_t>(max_vectors_per_output_chunk / 4, 1);
  ASSERT_LT(vectors_per_input_chunk, kVectorsPerChunk);
  for (auto name : kNames) {
    auto entries = RandomEntries(kDimensions, vectors_per_input_chunk, store_vector_payload());
    TestFrontiers frontiers(entries);
    frontiers.Largest().SetUpdateLog(std::string(1, name));
    ASSERT_OK(lsm.Insert(std::move(entries), { .frontiers = &frontiers }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
    ASSERT_OK(lsm.Flush(/* wait = */ true));
  }
  ASSERT_EQ(lsm.NumImmutableChunks(), kNames.size());

  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_GT(lsm.NumImmutableChunks(), kNames.size());
  // Each input chunk's update reaches the output chunks once.
  auto flushed = lsm.GetFlushedFrontier();
  ASSERT_TRUE(flushed);
  ASSERT_EQ(down_cast<const TestFrontier&>(*flushed).update_log(), kNames);
}

// Without a mem-store budget the single output chunk takes the whole input, so it must be sized
// for exactly the input rather than raised to vector_index_initial_chunk_size.
TEST_P(VectorLSMTest, CompactionChunkCapacityWithoutMemStoreLimit) {
  constexpr size_t kDimensions = 8;
  // Larger than the compaction input, otherwise raising to it would change nothing.
  constexpr size_t kVectorsPerChunk = 2048;
  constexpr size_t kVectorsPerInputChunk = 100;
  constexpr size_t kNumInputChunks = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kVectorsPerChunk));
  for (size_t i = 0; i < kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kVectorsPerInputChunk));
  }
  ASSERT_EQ(kNumInputChunks, lsm.NumImmutableChunks());

  auto capacities = ASSERT_RESULT(CompactAndCollectReservedCapacities(lsm));
  ASSERT_FALSE(capacities.empty()) << "Compaction created no output chunk";
  for (auto capacity : capacities) {
    ASSERT_EQ(capacity, kNumInputChunks * kVectorsPerInputChunk);
  }
}

// When the merge filter drops every vector, compaction outputs a single chunk that only carries
// the frontiers. It must not keep the empty index it merged into, which holds its full capacity
// for as long as the chunk lives.
TEST_P(VectorLSMTest, CompactionToNoVectorsKeepsNoIndex) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumEntries = 1000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  SetMergeFilter(storage::FilterDecision::kDiscard);

  auto mem_tracker = MemTracker::CreateTracker("vector_lsm_compaction_to_no_vectors");
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kNumEntries, vector_index::DistanceKind::kL2Squared, mem_tracker));
  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kNumEntries));
  ASSERT_EQ(1, lsm.NumImmutableChunks());

  ASSERT_OK(lsm.Compact(/* wait = */ true));
  ASSERT_EQ(1, lsm.NumImmutableChunks());
  ASSERT_EQ(0, mem_tracker->consumption());
}

// A new mutable chunk takes the insert's own chunk size when it has one, as backfill does, and
// otherwise the smaller of vector_index_initial_chunk_size and the vectors that fit into
// vector_index_initial_chunk_memstore_size_mb, either of which 0 disables. A batch larger than
// that gets a chunk of its own size.
TEST_P(VectorLSMTest, MutableChunkCapacity) {
  constexpr size_t kDimensions = 1024;
  constexpr size_t kMemLimitMb = 1;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  // Vectors that fit into kMemLimitMb. It depends on the backend's per-vector estimate, not on the
  // flags, so any LSM of these dimensions gives it.
  size_t vectors_for_mem_limit;
  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk = */ 0));
    vectors_for_mem_limit = lsm.EstimateNumVectorsForBytes(kMemLimitMb * 1_MB);
  }
  // The cases below assume the memory limit falls between their batch and chunk sizes.
  ASSERT_GT(vectors_for_mem_limit, 100);
  ASSERT_LT(vectors_for_mem_limit, 300);

  struct Case {
    std::string name;
    size_t max_vectors;
    size_t mem_limit_mb;
    size_t chunk_size;
    size_t batch_size;
    size_t expected_capacity;
  };
  const std::vector<Case> cases = {
    {"memory limit below count limit", 100000, kMemLimitMb, 0, 10, vectors_for_mem_limit},
    {"count limit below memory limit", 100, kMemLimitMb, 0, 10, 100},
    {"no count limit", 0, kMemLimitMb, 0, 10, vectors_for_mem_limit},
    {"no memory limit", 1000, 0, 0, 10, 1000},
    {"no limits", 0, 0, 0, 10, 10},
    {"insert chunk size below the default", 100000, kMemLimitMb, 50, 10, 50},
    {"batch above the default", 100000, kMemLimitMb, 0, 300, 300},
  };

  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_initial_chunk_memstore_size_mb) = c.mem_limit_mb;

    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, c.max_vectors));

    auto entries = RandomEntries(kDimensions, c.batch_size, store_vector_payload());
    TestFrontiers frontiers(entries);
    auto capacities = ASSERT_RESULT(CollectReservedCapacities([&] {
      return lsm.Insert(entries, { .frontiers = &frontiers, .chunk_size = c.chunk_size });
    }));
    ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

    ASSERT_EQ(capacities, std::vector<size_t>{c.expected_capacity});
  }
}

TEST(VectorLSMCompactionLimitTest, MaxMemStoreBytesFlagPriority) {
  constexpr size_t kCacheCapacity = 8_MB;
  const uint64_t old_mb = FLAGS_vector_index_compaction_chunk_max_memstore_size_mb;
  const uint32_t old_percentage = FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage;
  const uint32_t old_num_compactions = FLAGS_vector_index_num_compactions_limit;
  auto restore = ScopeExit([old_mb, old_percentage, old_num_compactions] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = old_mb;
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = old_percentage;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = old_num_compactions;
  });

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = 1;
  ASSERT_EQ(0, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));

  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 25;
  ASSERT_EQ(2_MB, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));
  ASSERT_EQ(0, TEST_GetCompactionChunkMaxMemStoreBytes(/* block_cache_capacity = */ 0));

  // Values above 100% are clamped to the full block cache capacity.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 125;
  ASSERT_EQ(kCacheCapacity, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));

  // The percentage limit is disabled when concurrent compactions are enabled.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = 2;
  ASSERT_EQ(0, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_num_compactions_limit) = 0;
  ASSERT_EQ(0, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));

  // Absolute MB size takes priority and remains enabled with concurrent compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 1;
  ASSERT_EQ(1_MB, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;
  ASSERT_EQ(1_MB, TEST_GetCompactionChunkMaxMemStoreBytes(kCacheCapacity));
}

// Reopen VectorLSM after chunked compaction and verify the multi-chunk manifest loads correctly.
TEST_P(VectorLSMTest, OpenAfterChunkedCompaction) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 4;
  constexpr size_t kMemStoreLimitMb = 1;

  ChunkedCompactionHelper compaction(*this);
  ASSERT_OK(compaction.Run(kDimensions, kNumInputChunks, kMemStoreLimitMb));

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, compaction.storage_dir));

  ASSERT_EQ(compaction.expected_output_chunks, lsm.NumImmutableChunks());

  const auto manifest_chunks =
      ASSERT_RESULT(LoadAliveManifestChunks(lsm.TEST_GetEnv(), compaction.storage_dir));
  ASSERT_EQ(compaction.expected_output_chunks, manifest_chunks.size());
  for (size_t i = 1; i < manifest_chunks.size(); ++i) {
    ASSERT_LE(manifest_chunks[i - 1].order_no(), manifest_chunks[i].order_no());
  }
}

TEST_P(VectorLSMTest, DefaultCompactionMergesMultipleChunks) {
  // Multiple input chunks merge into a single output chunk. Total surviving vectors exceed
  // vectors_per_chunk; CreateVectorIndex must reserve capacity for all input vectors.
  constexpr size_t kDimensions = 8;
  constexpr size_t kVectorsPerInputChunk = 32;
  constexpr size_t kNumInputChunks = 6;
  static_assert(kVectorsPerInputChunk <= kDefaultChunkSize);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = 0;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));

  for (size_t i = 0; i < kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kVectorsPerInputChunk));
  }
  ASSERT_EQ(kNumInputChunks, lsm.NumImmutableChunks());

  const size_t total_vectors = kVectorsPerInputChunk * kNumInputChunks;
  ASSERT_GT(total_vectors, kDefaultChunkSize);

  ASSERT_OK(lsm.Compact(/* wait = */ true));

  ASSERT_EQ(1, lsm.NumImmutableChunks());

  const auto manifest_chunks =
      ASSERT_RESULT(LoadAliveManifestChunks(lsm.TEST_GetEnv(), lsm.StorageDir()));
  ASSERT_EQ(1, manifest_chunks.size());
  ASSERT_EQ(kNumInputChunks - 1, manifest_chunks[0].order_no());
}

void VectorLSMTestBase::TestBootstrap(bool flush) {
  constexpr size_t kChunkSize  = kDefaultChunkSize;
  const     size_t kDimensions = GetNumDimensionsByEntries(kChunkSize * 4);

  {
    FloatVectorLSM lsm;
    ASSERT_OK(InitVectorLSM(lsm, kDimensions, kChunkSize));
    if (flush) {
      ASSERT_OK(lsm.Flush(true));
    }
  }

  {
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kChunkSize));
    auto frontier_ptr = lsm.GetFlushedFrontier();

    // Find entry idx by frontier's vertex id, inserted on the first step (InitVectorLSM).
    size_t frontier_entry_idx = 0;
    if (frontier_ptr) {
      const auto frontier_vertex_id = down_cast<TestFrontier*>(frontier_ptr.get())->vertex_id();
      for (; frontier_entry_idx < inserted_entries_.size(); ++frontier_entry_idx) {
        if (inserted_entries_[frontier_entry_idx].vector_id == frontier_vertex_id) {
          break;
        }
      }
      ASSERT_LT(frontier_entry_idx, inserted_entries_.size());
    }
    ASSERT_OK(InsertCube(lsm, kDimensions, kChunkSize, frontier_entry_idx));

    VerifyVectorLSM(lsm, kDimensions);
  }
}

TEST_P(VectorLSMTest, Bootstrap) {
  TestBootstrap(/* flush= */ false);
}

TEST_P(VectorLSMTest, BootstrapWithFlush) {
  TestBootstrap(/* flush= */ true);
}


TEST_P(VectorLSMTest, NotSavedChunk) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_delay_saving_first_chunk_ms) =
      1000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_skip_manifest_update_during_shutdown) = true;
  TestBootstrap(/* flush= */ false);
}

// A chunk's in-memory footprint follows how many vectors it holds, not the capacity it was
// opened with. hnswlib used to allocate all of its level-0 storage up front, so a tablet holding
// a handful of rows still charged a full chunk to the MemTracker from its first insert (#31838).
// Both the MemTracker charge and the real heap growth are checked: the former is computed by the
// wrapper, so on its own it would not notice an allocation that stayed eager.
TEST_P(VectorLSMTest, ChunkFootprintFollowsContent) {
  constexpr size_t kDimensions = 1024;
  constexpr size_t kVectorsPerChunk = 100000;
  constexpr size_t kNumEntries = 100;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto mem_tracker = MemTracker::CreateTracker("vector_lsm_chunk_footprint");

  const int64_t heap_before = GetTCMallocCurrentAllocatedBytes();
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kVectorsPerChunk, vector_index::DistanceKind::kL2Squared, mem_tracker));

  // What the chunk would cost if its footprint were sized by capacity instead of content.
  const size_t capacity_bytes = kVectorsPerChunk *
      (lsm.EstimateNumVectorsForBytes(1_MB) ? 1_MB / lsm.EstimateNumVectorsForBytes(1_MB) : 0);
  ASSERT_GT(capacity_bytes, 0);

  ASSERT_OK(InsertRandom(lsm, kDimensions, kNumEntries, kNumEntries));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  // Measured before any flush: a flush seals the chunk into the on-disk form and releases the
  // heap tracker, which would hide what we are checking.
  const int64_t consumption = mem_tracker->consumption();
  const int64_t heap_growth = GetTCMallocCurrentAllocatedBytes() - heap_before;
  LOG(INFO) << kNumEntries << " of " << kVectorsPerChunk << " vectors: consumption "
            << consumption << " bytes, heap growth " << heap_growth
            << " bytes, capacity-sized would be " << capacity_bytes << " bytes ("
            << (100.0 * consumption / capacity_bytes) << "% / "
            << (100.0 * heap_growth / capacity_bytes) << "%)";
  for (const auto& child : mem_tracker->ListChildren()) {
    LOG(INFO) << "  child '" << child->id() << "': " << child->consumption() << " bytes";
  }

  // Generous enough for the per-slot bookkeeping that is still sized by capacity (link locks,
  // element levels, the visited list), and for usearch's own rounding, while nowhere near the
  // capacity-sized footprint that the eager allocation produced.
  ASSERT_LT(consumption, static_cast<int64_t>(capacity_bytes / 4));
  // heap_before is 0 when tcmalloc is not in use, and then there is nothing to measure.
  if (heap_before != 0) {
    ASSERT_LT(heap_growth, static_cast<int64_t>(capacity_bytes / 4));
  }
}

// Searches run while inserts keep allocating hnswlib level-0 segments. At 8 dimensions a segment
// holds 4096 elements, so the 16384 inserts span four segments under concurrent readers.
// Afterwards every inserted vector must still be found by searching for itself, which fails if an
// element's data was written to or read from the wrong segment.
TEST_P(VectorLSMTest, ConcurrentSearchWhileInsertingAcrossSegments) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumEntries = 16384;
  constexpr size_t kBatchSize = 64;
  // Searches overlapping in the insert registry must not stall the completion of insert tasks.
  constexpr size_t kNumSearchers = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk = */ kNumEntries));

  std::atomic<size_t> num_searches{0};
  ThreadHolder threads;
  auto& stop = threads.stop_flag();
  for (size_t i = 0; i != kNumSearchers; ++i) {
    threads.AddThreadFunctor([&lsm, &stop, &num_searches] {
      std::uniform_real_distribution<> distribution;
      vector_index::SearchOptions options = { .max_num_results = 10, .ef = 0 };
      while (!stop.load()) {
        ASSERT_OK(lsm.Search(RandomFloatVector(kDimensions, distribution), options));
        ++num_searches;
      }
    });
  }

  ASSERT_OK(InsertRandom(lsm, kDimensions, kNumEntries, kBatchSize));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  threads.Stop();
  LOG(INFO) << num_searches.load() << " searches ran concurrently with the inserts";
  ASSERT_GT(num_searches.load(), 0);

  // Graph search is approximate, so allow a small miss rate; misaddressed data would lose far more.
  vector_index::SearchOptions options = { .max_num_results = 1, .ef = 0 };
  size_t found = 0;
  for (const auto& entry : inserted_entries_) {
    auto result = ASSERT_RESULT(lsm.Search(entry.vector, options));
    found += !result.empty() && result.front().vector_id == entry.vector_id;
  }
  LOG(INFO) << "Found " << found << " of " << inserted_entries_.size() << " vectors by self-search";
  ASSERT_GE(found * 100, inserted_entries_.size() * 99);
}

Result<std::string> VectorLSMTestBase::SaveDamagedChunks(size_t dimensions, size_t num_chunks) {
  // Damages every block larger than this.
  constexpr size_t kDamageStride = 128;
  const std::string kChunkFilePrefix = "vectorindex_";

  const auto old_enable_compactions = FLAGS_vector_index_enable_compactions;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  std::string storage_dir;
  {
    FloatVectorLSM lsm;
    RETURN_NOT_OK(OpenVectorLSM(lsm, dimensions, kDefaultChunkSize));
    storage_dir = lsm.StorageDir();
    for (size_t i = 0; i != num_chunks; ++i) {
      RETURN_NOT_OK(InsertRandomAndFlush(lsm, dimensions, kDefaultChunkSize));
    }
    SCHECK_EQ(lsm.NumImmutableChunks(), num_chunks, IllegalState, "Wrong number of chunks");
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = old_enable_compactions;

  auto files = VERIFY_RESULT(vector_index::ListVectorLSMFiles(env_.get(), storage_dir));
  size_t num_damaged_chunks = 0;
  for (const auto& file : files.manifest_and_chunk_files) {
    if (file.starts_with(kChunkFilePrefix)) {
      RETURN_NOT_OK(DamageYbHnswBlocks(JoinPathSegments(storage_dir, file), kDamageStride));
      ++num_damaged_chunks;
    }
  }
  SCHECK_EQ(num_damaged_chunks, num_chunks, IllegalState, "Wrong number of damaged chunks");
  return storage_dir;
}

// Reading a damaged chunk fails searches and compactions, but not later writes.
void VectorLSMTestBase::TestDamagedChunk(bool use_merge_tasks) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumChunks = 2;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  if (!use_merge_tasks) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_max_merge_tasks) = 0;
  }

  auto storage_dir = ASSERT_RESULT(SaveDamagedChunks(kDimensions, kNumChunks));

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
      /* mem_tracker = */ {}, storage_dir));

  FloatVectorLSM::Vector query_vector(kDimensions);
  auto search_result = lsm.Search(query_vector, vector_index::SearchOptions {
    .max_num_results = 10,
    .ef = 0,
  });
  ASSERT_NOK(search_result);
  ASSERT_TRUE(search_result.status().IsCorruption()) << search_result.status();

  auto status = lsm.Compact(/* wait= */ true);
  ASSERT_TRUE(status.IsCorruption()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "Block checksum mismatch");
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks);

  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks + 1);
}

// A search with a tenant returns only the vectors of the tenant, whether they are in the insert
// registry, the mutable chunk, a saved chunk or a merged chunk.
TEST_P(VectorLSMTest, Tenants) {
  if (!store_vector_payload()) {
    GTEST_SKIP() << "Only indexes with payloads have tenants";
  }
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumTenants = 4;
  constexpr size_t kVectorsPerTenant = 16;
  // Exact search scans all vectors, ignoring tenants.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 1;
  // Only the manual compaction below merges the chunks.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  // The payload is the tenant.
  tenant_extractor_ = [](Slice payload) -> Result<Slice> { return payload; };

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk= */ 1024));

  auto tenant_name = [](size_t tenant) { return Format("tenant_$0", tenant); };
  // Every tenant gets the same vectors.
  auto insert = [&lsm, &tenant_name] {
    FloatVectorLSM::InsertEntries entries;
    for (size_t tenant = 0; tenant != kNumTenants; ++tenant) {
      for (size_t i = 0; i != kVectorsPerTenant; ++i) {
        entries.push_back(FloatVectorLSM::InsertEntry {
          .vector_id = VectorId::GenerateRandom(),
          .vector = {static_cast<float>(i), 0, 0, 0},
          .payload = ValueBuffer(tenant_name(tenant)),
        });
      }
    }
    TestFrontiers frontiers(entries);
    return lsm.Insert(entries, { .frontiers = &frontiers });
  };
  auto check = [&lsm, &tenant_name](size_t vectors_per_tenant) {
    for (size_t tenant = 0; tenant != kNumTenants; ++tenant) {
      auto tenant_str = tenant_name(tenant);
      SCOPED_TRACE(tenant_str);
      auto results = ASSERT_RESULT(lsm.Search(
          {0, 0, 0, 0},
          vector_index::SearchOptions {
            .max_num_results = kNumTenants * vectors_per_tenant,
            .ef = kNumTenants * vectors_per_tenant,
            .tenant = tenant_str,
          }));
      ASSERT_EQ(results.size(), vectors_per_tenant);
      for (const auto& result : results) {
        ASSERT_EQ(result.payload.AsSlice(), tenant_str);
      }
    }
  };

  // Keeps the inserted vectors in the insert registry.
  CountDownLatch release_inserts(1);
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack(
      "VectorLSMInsertTask::Run:Begin", [&release_inserts](void*) { release_inserts.Wait(); });
  sync->EnableProcessing();
  auto cleanup = ScopeExit([sync, &release_inserts] {
    release_inserts.CountDown();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  // A search without a tenant fails even before the index has chunks.
  ASSERT_NOK(lsm.Search(
      {0, 0, 0, 0}, vector_index::SearchOptions {.max_num_results = 1, .ef = 1}));
  ASSERT_OK(insert());
  ASSERT_NO_FATALS(check(kVectorsPerTenant));

  release_inserts.CountDown();
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_NO_FATALS(check(kVectorsPerTenant));

  ASSERT_OK(lsm.Flush(/* wait= */ true));
  ASSERT_OK(insert());
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  ASSERT_OK(lsm.Flush(/* wait= */ true));
  ASSERT_EQ(lsm.NumSavedImmutableChunks(), 2);
  ASSERT_NO_FATALS(check(2 * kVectorsPerTenant));

  ASSERT_OK(lsm.Compact(/* wait= */ true));
  ASSERT_EQ(lsm.NumSavedImmutableChunks(), 1);
  ASSERT_NO_FATALS(check(2 * kVectorsPerTenant));
}

// Searches of a tenant, while inserts move vectors from the insert registry to the mutable chunk,
// return only the vectors of the tenant.
TEST_P(VectorLSMTest, TenantSearchesDuringInserts) {
  if (!store_vector_payload()) {
    GTEST_SKIP() << "Only indexes with payloads have tenants";
  }
  constexpr size_t kDimensions = 4;
  constexpr size_t kNumTenants = 4;
  constexpr size_t kNumBatches = 20;
  constexpr size_t kVectorsPerBatch = 4;
  constexpr size_t kVectorsPerTenant = kNumBatches * kVectorsPerBatch;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_exact) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_task_size) = 2;
  // The payload is the tenant.
  tenant_extractor_ = [](Slice payload) -> Result<Slice> { return payload; };

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, /* vectors_per_chunk= */ 1024));

  auto tenant_name = [](size_t tenant) { return Format("tenant_$0", tenant); };
  auto search = [&lsm](const std::string& tenant) {
    return lsm.Search(
        {0, 0, 0, 0},
        vector_index::SearchOptions {
          .max_num_results = 2 * kVectorsPerTenant,
          .ef = 2 * kVectorsPerTenant,
          .tenant = tenant,
        });
  };

  TestThreadHolder threads;
  for (size_t tenant = 0; tenant != kNumTenants; ++tenant) {
    threads.AddThreadFunctor(
        [&search, tenant_str = tenant_name(tenant), &stop = threads.stop_flag()] {
      while (!stop.load(std::memory_order_acquire)) {
        for (const auto& result : ASSERT_RESULT(search(tenant_str))) {
          ASSERT_EQ(result.payload.AsSlice(), tenant_str);
        }
      }
    });
  }
  for (size_t batch = 0; batch != kNumBatches; ++batch) {
    FloatVectorLSM::InsertEntries entries;
    for (size_t tenant = 0; tenant != kNumTenants; ++tenant) {
      for (size_t i = 0; i != kVectorsPerBatch; ++i) {
        entries.push_back(FloatVectorLSM::InsertEntry {
          .vector_id = VectorId::GenerateRandom(),
          .vector = {static_cast<float>(batch), static_cast<float>(i), 0, 0},
          .payload = ValueBuffer(tenant_name(tenant)),
        });
      }
    }
    TestFrontiers frontiers(entries);
    ASSERT_OK(lsm.Insert(entries, { .frontiers = &frontiers }));
  }
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));
  threads.Stop();

  for (size_t tenant = 0; tenant != kNumTenants; ++tenant) {
    const auto tenant_str = tenant_name(tenant);
    auto results = ASSERT_RESULT(search(tenant_str));
    ASSERT_EQ(results.size(), kVectorsPerTenant);
    for (const auto& result : results) {
      ASSERT_EQ(result.payload.AsSlice(), tenant_str);
    }
  }
}

TEST_P(VectorLSMTest, DamagedChunk) {
  TestDamagedChunk(/* use_merge_tasks= */ true);
}

TEST_P(VectorLSMTest, DamagedChunkWithoutMergeTasks) {
  TestDamagedChunk(/* use_merge_tasks= */ false);
}

// A background compaction that reads a damaged chunk stops background compactions, while writes and
// flushes go on. The next open runs one more compaction, which stops them again.
TEST_P(VectorLSMTest, DamagedChunkBackgroundCompaction) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumChunks = 4;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) = kNumChunks;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_ratio_min_merge_width) =
      kNumChunks;
  auto storage_dir = ASSERT_RESULT(SaveDamagedChunks(kDimensions, kNumChunks));

  std::atomic<size_t> num_compactions{0};
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("VectorLSM::CompactionTask::Run:Start", [&num_compactions](void*) {
    ++num_compactions;
  });
  sync_point->EnableProcessing();
  auto cleanup = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  for (size_t open = 1; open <= 2; ++open) {
    LOG(INFO) << "Open " << open;
    FloatVectorLSM lsm;
    ASSERT_OK(OpenVectorLSM(
        lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared,
        /* mem_tracker = */ {}, storage_dir));
    ASSERT_OK(LoggedWaitFor(
        [&num_compactions, open] { return num_compactions.load() == open; },
        MonoDelta::FromSeconds(30) * kTimeMultiplier, "Compaction started"));
    ASSERT_OK(WaitForCompactionsDone(lsm));
    // The failed compaction kept its inputs. Each open before this one added a chunk.
    const auto num_chunks = kNumChunks + open - 1;
    ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks);

    // Starts a compaction if background compactions are still on. Any range of kNumChunks chunks
    // includes damaged ones, so it would fail again.
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kDefaultChunkSize));
    ASSERT_OK(WaitForCompactionsDone(lsm));
    ASSERT_EQ(num_compactions.load(), open);
    ASSERT_EQ(lsm.NumImmutableChunks(), num_chunks + 1);
  }
}

// A compaction that runs out of memory keeps its input chunks and leaves the LSM usable, so a later
// compaction merges them.
TEST_P(VectorLSMTest, CompactionOutOfMemoryKeepsInputs) {
  constexpr size_t kDimensions = 8;
  constexpr size_t kNumChunks = 3;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  for (size_t i = 0; i != kNumChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kDefaultChunkSize));
  }
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_insert_out_of_memory) = true;
  auto status = lsm.Compact(/* wait= */ true);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_vector_index_insert_out_of_memory) = false;
  ASSERT_TRUE(status.IsServiceUnavailable()) << status;
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks);

  // An LSM in the failed state would reject this insert.
  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, kDefaultChunkSize));
  ASSERT_OK(lsm.Compact(/* wait= */ true));
  ASSERT_EQ(lsm.NumImmutableChunks(), 1);
}

// A background compaction that runs out of memory after saving an output chunk must wait for the
// next flush: the save changes the serial number, which would otherwise resubmit it right away to
// pick the same chunks and fail again.
TEST_P(VectorLSMTest, CompactionOutOfMemoryWaitsForFlush) {
  constexpr size_t kDimensions = 16;
  constexpr size_t kNumInputChunks = 3;
  // Of the 8MB test block cache. Small output chunks keep the inserts and merges within the
  // sanitizer timeouts.
  constexpr uint32_t kBlockCachePercentage = 2;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_chunk_max_memstore_size_mb) = 0;
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_vector_index_compaction_chunk_max_memstore_size_percentage) = kBlockCachePercentage;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_files_number_compaction_trigger) =
      narrow_cast<int32_t>(kNumInputChunks);
  // Equal chunks: size amp picks all of them.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_compaction_size_amp_max_percent) = 100;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, kDimensions, kDefaultChunkSize));
  // Each input chunk holds one output chunk's worth of vectors, so the merge saves several.
  const auto vectors_per_input_chunk =
      lsm.EstimateNumVectorsForBytes(block_cache_->capacity() * kBlockCachePercentage / 100);
  ASSERT_GT(vectors_per_input_chunk, 0);
  for (size_t i = 0; i + 1 != kNumInputChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  }

  // Every compaction saves its first output chunk and runs out of memory before the second.
  std::atomic<size_t> num_saves{0};
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("VectorLSM::Merger::Merge:BeforeSave", [&num_saves](void* arg) {
    if (++num_saves % 2 == 0) {
      *static_cast<Status*>(arg) = STATUS(ServiceUnavailable, "Injected out of memory");
    }
  });
  sync_point->EnableProcessing();
  auto se = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  // The last input chunk's flush starts a background compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = true;
  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  ASSERT_OK(WaitFor(
      [&num_saves] { return num_saves.load() >= 2; }, 10s * kTimeMultiplier,
      "Compaction ran out of memory"));
  ASSERT_OK(WaitForCompactionsDone(lsm));
  ASSERT_EQ(num_saves.load(), 2);
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumInputChunks);

  ASSERT_OK(InsertRandomAndFlush(lsm, kDimensions, vectors_per_input_chunk));
  ASSERT_OK(WaitFor(
      [&num_saves] { return num_saves.load() > 2; }, 10s * kTimeMultiplier,
      "Compaction retried after flush"));
}

// Verifies that VectorLSM::EstimateNumVectorsForBytes returns a vector count whose actual on-disk
// chunk size is close to the requested byte budget. This exercises the per-vector memory
// accounting in the underlying ann_methods wrapper. The MemTracker consumption is logged for
// visibility but not asserted on, because the gross heap usage reported by the wrapper does not
// line up neatly with the per-vector cost model used by EstimateNumVectorsForBytes.
TEST_P(VectorLSMTest, EstimateNumVectorsForBytes) {
  constexpr size_t kDimensions = 64;
  constexpr size_t kBytesLimit = 1_MB;

  // Avoid background compactions interfering with the size measurement.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;

  auto mem_tracker = MemTracker::CreateTracker("vector_lsm_num_vectors_for_bytes");

  FloatVectorLSM lsm;
  // The InsertContext below sizes the mutable chunk.
  ASSERT_OK(OpenVectorLSM(
      lsm, kDimensions, kDefaultChunkSize, vector_index::DistanceKind::kL2Squared, mem_tracker));

  const size_t num_vectors = lsm.EstimateNumVectorsForBytes(kBytesLimit);
  LOG(INFO) << "EstimateNumVectorsForBytes(" << kBytesLimit << ") = " << num_vectors;
  ASSERT_GT(num_vectors, 0u);

  inserted_entries_ = RandomEntries(kDimensions, num_vectors, store_vector_payload());
  for (size_t i = 0; i < inserted_entries_.size(); ++i) {
    key_value_storage_.StoreVector(inserted_entries_[i].vector_id, i + 1);
  }

  TestFrontiers frontiers(inserted_entries_);
  ASSERT_OK(lsm.Insert(inserted_entries_, {
    .frontiers = &frontiers,
    .chunk_size = num_vectors,
  }));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm, 120s));

  // Snapshot tracker consumption while the in-memory chunk is fully built but before the flush
  // turns it into a serialized (or YbHnsw) chunk that uses a different memory layout. The
  // wrappers create two child trackers ("index_data" and "search_contexts"); we log them
  // separately so that each ann backend's split is visible.
  const int64_t total_consumption = mem_tracker->consumption();
  LOG(INFO) << "MemTracker consumption (total): " << total_consumption << " bytes, budget: "
            << kBytesLimit << " bytes, ratio: "
            << (static_cast<double>(total_consumption) / kBytesLimit);
  for (const auto& child : mem_tracker->ListChildren()) {
    LOG(INFO) << "  child '" << child->id() << "': " << child->consumption() << " bytes";
  }

  ASSERT_OK(lsm.Flush(/* wait = */ true));

  // The estimate models the per-vector cost of the index itself and knows nothing about the
  // attached payloads, so compare the budget against the index file, without the payload file.
  const auto file_sizes = lsm.TEST_LatestChunkFileSizes();
  const uint64_t on_disk_size = file_sizes.index_file;
  const double ratio = static_cast<double>(on_disk_size) / kBytesLimit;
  LOG(INFO) << "On-disk chunk size: " << on_disk_size << " bytes, payload file size: "
            << file_sizes.payload_file << " bytes, budget: " << kBytesLimit
            << " bytes, ratio: " << ratio;

  // The byte budget approximates in-memory consumption: it includes per-vector pointer tables
  // (vectors_lookup_, nodes_, linkLists_) that don't make it into the serialized chunk file,
  // so the on-disk size is expected to be smaller than the budget but still close to it. The
  // exact ratio depends on the in-memory layout of the backend the chunk was built with.
  constexpr double on_disk_lower_bound_ratio = 0.65;
  ASSERT_GE(on_disk_size, kBytesLimit * on_disk_lower_bound_ratio);
  ASSERT_LE(on_disk_size, kBytesLimit);
}

TEST_F(VectorLSMHnswlibTest, MergeChunkResults) {
  const auto kIds = GenerateVectorIds(7);

  using ChunkResults = std::vector<vector_index::VectorWithDistance<float>>;
  ChunkResults a_src = {{kIds[4], 1}, {kIds[2], 3}, {kIds[0], 5}, {kIds[5], 7}};
  ChunkResults b_src = {{kIds[1], 2}, {kIds[2], 3}, {kIds[3], 4}, {kIds[6], 7}, {kIds[5], 7}};
  for (size_t i = 1; i != a_src.size() + b_src.size(); ++i) {
    auto a = a_src;
    auto b = b_src;
    MergeChunkResults(a, b, i);
    auto sum = a_src;
    sum.insert(sum.end(), b_src.begin(), b_src.end());
    std::sort(sum.begin(), sum.end());
    sum.erase(std::unique(sum.begin(), sum.end()), sum.end());
    sum.resize(std::min(i, sum.size()));
    ASSERT_EQ(a, sum);
  }
}

class VectorLSMDestroyTest : public VectorLSMHnswlibTest {
 protected:
  void SetUp() override {
    VectorLSMHnswlibTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vector_index_enable_compactions) = false;
    sync_point_ = SyncPoint::GetInstance();
  }

  void TearDown() override {
    sync_point_->DisableProcessing();
    sync_point_->ClearAllCallBacks();
    VectorLSMHnswlibTest::TearDown();
  }

  // Runs `functor` on another thread, counting `done` down when it returns.
  void RunInThread(std::function<void()> functor, CountDownLatch& done) {
    threads_.AddThreadFunctor([functor = std::move(functor), &done] {
      functor();
      done.CountDown();
    });
  }

  // Unparks the sync point callback and joins the threads before the test locals they use go away.
  auto MakeCleanup(CountDownLatch& release) {
    return ScopeExit([this, &release] {
      release.CountDown();
      threads_.JoinAll();
    });
  }

  void CheckStorageDeleted(FloatVectorLSM& lsm) {
    ASSERT_FALSE(lsm.TEST_GetEnv()->DirExists(lsm.StorageDir()));
  }

  SyncPoint* sync_point_ = nullptr;
  TestThreadHolder threads_;
};

// A flush waiting for the inserts of its chunk returns once the destroy starts, without waiting for
// them.
TEST_F(VectorLSMDestroyTest, ReleasesFlushWaiter) {
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));

  CountDownLatch insert_parked(1);
  CountDownLatch release_insert(1);
  CountDownLatch flush_queued(1);
  CountDownLatch flushed(1);
  Status flush_status;
  sync_point_->SetCallBack("VectorLSMInsertTask::DoInsert:Entry", [&](void*) {
    insert_parked.CountDown();
    release_insert.Wait();
  });
  sync_point_->SetCallBack("VectorLSM::Flush:AfterDoFlush", [&](void*) {
    flush_queued.CountDown();
  });
  sync_point_->EnableProcessing();
  auto cleanup = MakeCleanup(release_insert);

  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_TRUE(insert_parked.WaitFor(5s));
  RunInThread([&lsm, &flush_status] { flush_status = lsm.Flush(/* wait = */ true); }, flushed);
  ASSERT_TRUE(flush_queued.WaitFor(5s));
  ASSERT_FALSE(flushed.WaitFor(20ms));

  lsm.StartDestroy();
  ASSERT_TRUE(flushed.WaitFor(5s));
  ASSERT_TRUE(flush_status.IsShutdownInProgress()) << flush_status;

  release_insert.CountDown();
  ASSERT_OK(lsm.Destroy());
  CheckStorageDeleted(lsm);
}

// A flush that passed the running check before the destroy started queues its chunk after the
// flush waiters were released. The chunk is not saved.
TEST_F(VectorLSMDestroyTest, SkipsChunkFlushedAfterStart) {
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  CountDownLatch flush_parked(1);
  CountDownLatch release_flush(1);
  CountDownLatch flushed(1);
  Status flush_status;
  std::atomic<size_t> num_saves{0};
  sync_point_->SetCallBack("VectorLSM::Flush:Status", [&](void*) {
    flush_parked.CountDown();
    release_flush.Wait();
  });
  sync_point_->SetCallBack("VectorLSM::DoSaveChunk:Status", [&num_saves](void*) {
    ++num_saves;
  });
  sync_point_->EnableProcessing();
  auto cleanup = MakeCleanup(release_flush);

  RunInThread([&lsm, &flush_status] { flush_status = lsm.Flush(/* wait = */ true); }, flushed);
  ASSERT_TRUE(flush_parked.WaitFor(5s));

  lsm.StartDestroy();
  release_flush.CountDown();
  ASSERT_TRUE(flushed.WaitFor(5s));
  ASSERT_TRUE(flush_status.IsShutdownInProgress()) << flush_status;

  ASSERT_OK(lsm.Destroy());
  ASSERT_EQ(num_saves, 0);
  CheckStorageDeleted(lsm);
}

// A chunk save already in progress runs to the end: Destroy waits for it.
TEST_F(VectorLSMDestroyTest, WaitsForSaveInProgress) {
  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, 1000));
  ASSERT_OK(InsertRandom(lsm, 4, 8));
  ASSERT_OK(WaitForBackgroundInsertsDone(lsm));

  CountDownLatch save_parked(1);
  CountDownLatch release_save(1);
  CountDownLatch destroyed(1);
  Status destroy_status;
  sync_point_->SetCallBack("VectorLSM::DoSaveChunk:Status", [&](void*) {
    save_parked.CountDown();
    release_save.Wait();
  });
  sync_point_->EnableProcessing();
  auto cleanup = MakeCleanup(release_save);

  ASSERT_OK(lsm.Flush(/* wait = */ false));
  ASSERT_TRUE(save_parked.WaitFor(5s));
  RunInThread([&lsm, &destroy_status] { destroy_status = lsm.Destroy(); }, destroyed);
  ASSERT_FALSE(destroyed.WaitFor(200ms));

  release_save.CountDown();
  ASSERT_TRUE(destroyed.WaitFor(5s));
  ASSERT_OK(destroy_status);
  CheckStorageDeleted(lsm);
}

// The merge tasks of a running compaction skip their vectors once the destroy starts, and Destroy
// waits for the compaction.
TEST_F(VectorLSMDestroyTest, CancelsMerge) {
  constexpr size_t kNumChunks = 2;

  FloatVectorLSM lsm;
  ASSERT_OK(OpenVectorLSM(lsm, 4, kDefaultChunkSize));
  for (size_t i = 0; i != kNumChunks; ++i) {
    ASSERT_OK(InsertRandomAndFlush(lsm, 4, kDefaultChunkSize));
  }

  CountDownLatch merge_parked(1);
  CountDownLatch release_merge(1);
  CountDownLatch destroyed(1);
  Status destroy_status;
  std::atomic<size_t> num_merged{0};
  sync_point_->SetCallBack("VectorLSM::DoMergeWithThreadPool:AfterAllocate", [&](void*) {
    merge_parked.CountDown();
    release_merge.Wait();
  });
  sync_point_->SetCallBack("VectorLSMInsertTask::DoInsert:Entry", [&num_merged](void*) {
    ++num_merged;
  });
  sync_point_->EnableProcessing();
  auto cleanup = MakeCleanup(release_merge);

  ASSERT_OK(lsm.Compact(/* wait= */ false));
  ASSERT_TRUE(merge_parked.WaitFor(5s));
  lsm.StartDestroy();
  RunInThread([&lsm, &destroy_status] { destroy_status = lsm.Destroy(); }, destroyed);
  ASSERT_FALSE(destroyed.WaitFor(200ms));

  release_merge.CountDown();
  ASSERT_TRUE(destroyed.WaitFor(5s));
  ASSERT_OK(destroy_status);
  ASSERT_EQ(num_merged, 0);
  ASSERT_EQ(lsm.NumImmutableChunks(), kNumChunks);
  CheckStorageDeleted(lsm);
}

INSTANTIATE_TEST_SUITE_P(
    ,
    VectorLSMTest,
    testing::Values(
        vector_index::StoreVectorPayload::kTrue, vector_index::StoreVectorPayload::kFalse),
    ParamToString);

}  // namespace yb::ann_methods
