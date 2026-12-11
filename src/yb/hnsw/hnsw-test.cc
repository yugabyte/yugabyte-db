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

#include "yb/hnsw/hnsw.h"
#include "yb/hnsw/hnsw_block_cache.h"
#include "yb/hnsw/rabitq.h"
#include "yb/hnsw/vector_index_test_base.h"

#include "yb/rocksdb/cache.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/env.h"
#include "yb/util/faststring.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/distance.h"
#include "yb/vector_index/hnsw_options.h"
#include "yb/vector_index/hnswlib_include.h"
#include "yb/vector_index/usearch_include_wrapper_internal.h"
#include "yb/vector_index/vector_index_if.h"
#include "yb/vector_index/vector_payload_map.h"

using namespace std::chrono_literals;
using namespace yb::size_literals;

DECLARE_bool(TEST_enable_sync_points);
DECLARE_bool(TEST_yb_hnsw_ignore_block_trailers);
DECLARE_bool(yb_hnsw_separate_coordinates);
DECLARE_bool(yb_hnsw_keep_new_blocks_in_cache);
DECLARE_bool(yb_hnsw_rabitq);
DECLARE_bool(yb_hnsw_write_block_checksums);
DECLARE_uint64(yb_hnsw_max_block_size);

METRIC_DEFINE_entity(table);

namespace yb::hnsw {

using IndexImpl = HnswlibIndex<YbHnsw::DistanceType>;

// Whether the vector ids of the deletions share their first 4 bytes, see TestDeletions.
YB_STRONGLY_TYPED_BOOL(CommonPrefix);

constexpr size_t kConnectivity = 64;
constexpr size_t kExpansionAdd = 128;
constexpr size_t kExpansionSearch = 64;

UsearchMetric::Impl CreateMetric(size_t dimensions, vector_index::DistanceKind kind) {
  return vector_index::HNSWOptions{.dimensions = dimensions, .distance_kind = kind}
      .CreateMetric<FloatVector>();
}

struct AcceptAllVectors {
  bool operator()(const vector_index::VectorId& id, Slice payload) const {
    return true;
  }
};

// Builds the reference graph with the metric product YbHnsw searches with (UsearchMetric), so
// YbHnsw and hnswlib compute bitwise identical distances and their results can be compared exactly.
class UsearchSpace : public hnswlib::SpaceInterface<YbHnsw::DistanceType> {
 public:
  explicit UsearchSpace(const UsearchMetric::Impl& metric)
      : metric_(metric), data_size_(metric.bytes_per_vector()) {}

  size_t get_data_size() override {
    return data_size_;
  }

  hnswlib::DISTFUNC<YbHnsw::DistanceType> get_dist_func() override {
    return &DistFunc;
  }

  void* get_dist_func_param() override {
    return &metric_;
  }

 private:
  static YbHnsw::DistanceType DistFunc(const void* lhs, const void* rhs, const void* arg) {
    return vector_index::MetricDistance(*static_cast<const UsearchMetric::Impl*>(arg), lhs, rhs);
  }

  UsearchMetric::Impl metric_;
  size_t data_size_;
};

class HnswlibFilter : public hnswlib::BaseFilterFunctor<vector_index::VectorId> {
 public:
  explicit HnswlibFilter(const vector_index::VectorFilter& filter) : filter_(filter) {}

  bool operator()(vector_index::VectorId id, size_t internal_id) override {
    return filter_(id, Slice());
  }

 private:
  const vector_index::VectorFilter& filter_;
};

class YbHnswTest : public VectorIndexTestBase {
 protected:
  YbHnswTest() {}

  static std::string PayloadForVector(const vector_index::VectorId& vector_id) {
    return "value_" + vector_id.ToString();
  }

  void InsertRandomVector(Vector& holder) {
    RandomVector(holder);
    auto vector_id = vector_index::VectorId::GenerateRandom();
    auto slot = index_->addPoint(holder.data(), vector_id);
    payloads_.Insert(slot, PayloadForVector(vector_id));
  }

  void InsertRandomVectors(size_t count, vector_index::DistanceKind kind) {
    metric_ = CreateMetric(dimensions_, kind);
    space_.emplace(metric_);
    yb_hnsw_.emplace(metric_, block_cache_);

    index_.emplace(
        &*space_, max_vectors_, kConnectivity, kExpansionAdd, /* random_seed= */ 100,
        /* allow_replace_deleted= */ false, kExpansionSearch);
    payloads_.Reserve(max_vectors_);

    Vector holder;
    for (size_t i = 0; i != count; ++i) {
      InsertRandomVector(holder);
    }
  }

  void VerifySearch(
      const Vector& query_vector, size_t max_results, YbHnswSearchContext* context = nullptr) {
    if (!context) {
      context = &context_;
    }
    auto options = MakeSearchOptions(max_results);
    HnswlibFilter hnswlib_filter(options.filter);
    auto hnswlib_results = index_->searchKnnCloserFirst(
        query_vector.data(), max_results, &hnswlib_filter, options.ef);
    auto yb_hnsw_results = ASSERT_RESULT(yb_hnsw_->Search(query_vector.data(), options, *context));
    ASSERT_EQ(hnswlib_results.size(), yb_hnsw_results.size());
    for (size_t j = 0; j != hnswlib_results.size(); ++j) {
      const auto& [distance, vector_id, _] = hnswlib_results[j];
      std::decay_t<decltype(yb_hnsw_results.front())> expected(vector_id, distance);
      ASSERT_EQ(AsString(expected), AsString(yb_hnsw_results[j]));
      ASSERT_EQ(yb_hnsw_results[j].payload.ToStringBuffer(),
                PayloadForVector(yb_hnsw_results[j].vector_id));
    }
    options.filter = nullptr;
    auto unfiltered_results = ASSERT_RESULT(
        yb_hnsw_->Search(query_vector.data(), options, *context));
    ASSERT_EQ(AsString(yb_hnsw_results), AsString(unfiltered_results));
  }

  // getDataByLabel does not work with UsearchSpace, which has no dimensions in its parameter.
  const float* IndexVector(const vector_index::VectorId& vector_id) const {
    return pointer_cast<const float*>(
        index_->getDataByInternalId(index_->label_lookup_.at(vector_id)));
  }

  vector_index::SearchOptions MakeSearchOptions(size_t max_results) const {
    return vector_index::SearchOptions {
      .max_num_results = max_results,
      .ef = kExpansionSearch,
      .filter = AcceptAllVectors(),
    };
  }

  std::vector<Vector> PrepareRandom(bool load, size_t num_vectors, size_t num_searches);
  Status InitYbHnsw(bool load);

  // Saves num_vectors random vectors to a YbHnsw file, damages every block of it and opens it.
  // Returns the file's original contents.
  Result<std::string> InitDamagedYbHnsw(size_t num_vectors);

  std::string YbHnswPath() {
    return GetTestPath("0.yb_hnsw");
  }

  void TestSimple(bool load);
  void TestRandom(bool load, size_t background_threads);
  void TestDeletions(size_t num_vectors, CommonPrefix common_prefix);
  void TestRaBitQEstimate(vector_index::DistanceKind kind);
  void TestRaBitQ(vector_index::DistanceKind kind, bool load);

  UsearchMetric::Impl metric_;
  std::optional<UsearchSpace> space_;
  std::optional<IndexImpl> index_;
  vector_index::VectorPayloadMap payloads_;
  std::optional<YbHnsw> yb_hnsw_;
  YbHnswSearchContext context_;
};

Status YbHnswTest::InitYbHnsw(bool load) {
  auto path = YbHnswPath();
  if (load) {
    {
      YbHnsw temp(metric_, block_cache_);
      RETURN_NOT_OK(temp.Import(*index_, path, &payloads_, /* deletions= */ {}));
    }
    RETURN_NOT_OK(yb_hnsw_->Init(path));
  } else {
    RETURN_NOT_OK(yb_hnsw_->Import(*index_, path, &payloads_, /* deletions= */ {}));
  }
  return Status::OK();
}

void YbHnswTest::TestSimple(bool load) {
  constexpr size_t kNumVectors = 100;
  constexpr size_t kNumSearches = 10;
  constexpr size_t kMaxResults = 10;

  InsertRandomVectors(kNumVectors, vector_index::DistanceKind::kL2Squared);
  ASSERT_OK(InitYbHnsw(load));

  Vector query_vector;
  for (size_t i = 0; i != kNumSearches; ++i) {
    RandomVector(query_vector);
    ASSERT_NO_FATALS(VerifySearch(query_vector, kMaxResults));
  }
}

TEST_F(YbHnswTest, Simple) {
  TestSimple(/* load= */ false);
}

TEST_F(YbHnswTest, Persistence) {
  TestSimple(/* load= */ true);
}

TEST_F(YbHnswTest, SeparateCoordinates) {
  TestSimple(/* load= */ true);
  ASSERT_GT(yb_hnsw_->header().coordinates_amount_per_block, 0U);
}

// Files written by older releases, or while yb_hnsw_separate_coordinates is off.
TEST_F(YbHnswTest, InlineCoordinates) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_separate_coordinates) = false;
  TestSimple(/* load= */ true);
  ASSERT_EQ(yb_hnsw_->header().coordinates_amount_per_block, 0U);
}

// Files written by older releases, or while yb_hnsw_write_block_checksums is off.
TEST_F(YbHnswTest, WithoutBlockTrailers) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_write_block_checksums) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_separate_coordinates) = false;
  TestSimple(/* load= */ true);
  ASSERT_EQ(ASSERT_RESULT(YbHnswFooterFlags(YbHnswPath())), 0x01);
}

// Searches a file without trailers through the cache that Import returns, which does not read the
// footer.
TEST_F(YbHnswTest, WithoutBlockTrailersImported) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_write_block_checksums) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_separate_coordinates) = false;
  TestSimple(/* load= */ false);
  ASSERT_EQ(ASSERT_RESULT(YbHnswFooterFlags(YbHnswPath())), 0x01);
}

// An older release, i.e. after a rollback, ignores block trailers.
TEST_F(YbHnswTest, IgnoreBlockTrailers) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_yb_hnsw_ignore_block_trailers) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_separate_coordinates) = false;
  TestSimple(/* load= */ true);
  ASSERT_EQ(ASSERT_RESULT(YbHnswFooterFlags(YbHnswPath())), 0x03);
}

// A file with flags this build does not know, or without the base flag, fails to load instead of
// being misread.
TEST_F(YbHnswTest, UnknownFooterFlags) {
  TestSimple(/* load= */ true);
  const auto path = YbHnswPath();
  for (uint8_t flags : {0x7f, 0x02}) {
    ASSERT_OK(SetYbHnswFooterFlags(path, flags));
    YbHnsw yb_hnsw(metric_, block_cache_);
    auto status = yb_hnsw.Init(path);
    ASSERT_TRUE(status.IsCorruption()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), "Unsupported vector index file flags");
  }
}

Result<std::string> YbHnswTest::InitDamagedYbHnsw(size_t num_vectors) {
  // Smaller than the vector data block of the entry vector, which every search reads.
  constexpr size_t kDamageStride = 512;

  InsertRandomVectors(num_vectors, vector_index::DistanceKind::kL2Squared);
  const auto path = YbHnswPath();
  {
    YbHnsw temp(metric_, block_cache_);
    RETURN_NOT_OK(temp.Import(*index_, path, &payloads_, /* deletions= */ {}));
  }
  faststring original;
  RETURN_NOT_OK(ReadFileToString(env_.get(), path, &original));
  RETURN_NOT_OK(DamageYbHnswBlocks(path, kDamageStride));
  RETURN_NOT_OK(yb_hnsw_->Init(path));
  return original.ToString();
}

TEST_F(YbHnswTest, DamagedBlock) {
  constexpr size_t kNumVectors = 1000;
  constexpr size_t kNumSearches = 10;
  constexpr size_t kMaxResults = 10;

  ASSERT_RESULT(InitDamagedYbHnsw(kNumVectors));

  Vector query_vector;
  for (size_t i = 0; i != kNumSearches; ++i) {
    RandomVector(query_vector);
    auto result = yb_hnsw_->Search(query_vector.data(), MakeSearchOptions(kMaxResults), context_);
    ASSERT_NOK(result);
    ASSERT_TRUE(result.status().IsCorruption()) << result.status();
    ASSERT_STR_CONTAINS(result.status().message().ToBuffer(), "Block checksum mismatch");
  }
}

// A failed load is not kept: once the file is repaired, the next search reads the block again.
TEST_F(YbHnswTest, DamagedBlockRepaired) {
  constexpr size_t kNumVectors = 1000;
  constexpr size_t kMaxResults = 10;

  auto original = ASSERT_RESULT(InitDamagedYbHnsw(kNumVectors));
  auto query_vector = RandomVector();
  auto result = yb_hnsw_->Search(query_vector.data(), MakeSearchOptions(kMaxResults), context_);
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsCorruption()) << result.status();

  // Rewrites the file in place, so the open file reads the repaired blocks.
  ASSERT_OK(WriteStringToFile(env_.get(), original, YbHnswPath()));
  ASSERT_NO_FATALS(VerifySearch(query_vector, kMaxResults));
}

// A search that waits for another search to load a block gets the error of that load and releases
// the block, so the block is read again later and nothing stays pinned in the block cache.
TEST_F(YbHnswTest, DamagedBlockConcurrentLoad) {
  constexpr size_t kNumVectors = 1000;
  constexpr size_t kMaxResults = 10;

  auto original = ASSERT_RESULT(InitDamagedYbHnsw(kNumVectors));

  // Holds the first load until the other search waits for it. Both searches start with the same
  // block.
  CountDownLatch loading(1);
  CountDownLatch waiting(1);
  std::atomic<bool> first_load{true};
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  auto* sync_point = SyncPoint::GetInstance();
  sync_point->SetCallBack("CachedBlock::Load", [&loading, &waiting, &first_load](void*) {
    if (first_load.exchange(false)) {
      loading.CountDown();
      waiting.WaitFor(10s * kTimeMultiplier);
    }
  });
  sync_point->SetCallBack("CachedBlock::Take:WaitForLoad", [&waiting](void*) {
    waiting.CountDown();
  });
  sync_point->EnableProcessing();
  auto cleanup = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  auto query_vector = RandomVector();
  std::array<Status, 2> statuses;
  TestThreadHolder threads;
  for (auto& status : statuses) {
    if (&status != &statuses.front()) {
      ASSERT_TRUE(loading.WaitFor(10s * kTimeMultiplier));
    }
    threads.AddThreadFunctor([this, &query_vector, &status] {
      YbHnswSearchContext context;
      status = ResultToStatus(
          yb_hnsw_->Search(query_vector.data(), MakeSearchOptions(kMaxResults), context));
    });
  }
  threads.JoinAll();
  ASSERT_EQ(waiting.count(), 0);
  for (const auto& status : statuses) {
    ASSERT_TRUE(status.IsCorruption()) << status;
  }

  ASSERT_OK(WriteStringToFile(env_.get(), original, YbHnswPath()));
  ASSERT_NO_FATALS(VerifySearch(query_vector, kMaxResults));
  ASSERT_EQ(rocksdb_cache_->GetPinnedUsage(), 0);
}

std::vector<Vector> YbHnswTest::PrepareRandom(
    bool load, size_t num_vectors, size_t num_searches) {
  EXPECT_LE(num_vectors, max_vectors_);
  InsertRandomVectors(num_vectors, vector_index::DistanceKind::kL2Squared);
  EXPECT_OK(InitYbHnsw(load));

  std::vector<Vector> query_vectors(num_searches);
  for (auto& vector : query_vectors) {
    RandomVector(vector);
  }
  return query_vectors;
}

void YbHnswTest::TestRandom(bool load, size_t background_threads = 0) {
  constexpr size_t kNumVectors = 65535;
  constexpr size_t kNumSearches = 1024;
  constexpr size_t kMaxResults = 20;

  auto query_vectors = PrepareRandom(load, kNumVectors, kNumSearches);

  if (background_threads) {
    ThreadHolder threads;
    for (size_t i = 0; i < background_threads; ++i) {
      threads.AddThread([this, &stop = threads.stop_flag(), &query_vectors] {
        YbHnswSearchContext context;
        while (!stop.load()) {
          size_t index = RandomUniformInt<size_t>(0, query_vectors.size() - 1);
          ASSERT_NO_FATALS(VerifySearch(query_vectors[index], kMaxResults, &context));
        }
      });
    }
    threads.WaitAndStop(10s);
  } else {
    for (const auto& query_vector : query_vectors) {
      ASSERT_NO_FATALS(VerifySearch(query_vector, kMaxResults));
    }
  }
}

void YbHnswTest::TestDeletions(size_t num_vectors, CommonPrefix common_prefix) {
  constexpr size_t kNumDeletions = 10000;
  constexpr size_t kNumMissing = 1000;
  constexpr size_t kMaxResults = 10;
  constexpr uint8_t kFooterDeletions = 0x08;

  // So the deletions take at least 8 bits, and their entries skip the first byte of the vector id.
  const auto old_max_block_size = FLAGS_yb_hnsw_max_block_size;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_max_block_size) = 1_KB;
  auto restore_max_block_size = ScopeExit([old_max_block_size] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_max_block_size) = old_max_block_size;
  });

  InsertRandomVectors(num_vectors, vector_index::DistanceKind::kL2Squared);
  auto random_vector_id = [common_prefix] {
    auto result = vector_index::VectorId::GenerateRandom();
    if (!common_prefix) {
      return result;
    }
    std::array<std::byte, sizeof(vector_index::VectorId)> bytes;
    memcpy(bytes.data(), result.data(), bytes.size());
    memset(bytes.data(), 0, sizeof(uint32_t));
    return vector_index::TryFullyDecodeVectorId(Slice(bytes.data(), bytes.size()));
  };
  vector_index::VectorLSMDeletionList deletions;
  for (size_t i = 0; i != kNumDeletions; ++i) {
    deletions.push_back(vector_index::VectorLSMDeletion {
      .vector_id = random_vector_id(),
      .hybrid_time = HybridTime(RandomUniformInt<uint64_t>(1, 1'000'000'000)),
    });
  }
  std::ranges::sort(deletions, {}, &vector_index::VectorLSMDeletion::vector_id);
  // One lookup per pass, as a search keeps one, so the later lookups use the blocks it took.
  auto check_deletions = [&deletions, &random_vector_id](const YbHnsw& yb_hnsw) {
    YbHnswDeletionsLookup lookup(yb_hnsw);
    for (const auto& deletion : deletions) {
      ASSERT_EQ(ASSERT_RESULT(lookup.Find(deletion.vector_id)), deletion.hybrid_time);
    }
    for (size_t i = 0; i != kNumMissing; ++i) {
      ASSERT_EQ(ASSERT_RESULT(lookup.Find(random_vector_id())), HybridTime::kInvalid);
    }
    vector_index::VectorLSMDeletionList read_deletions;
    ASSERT_OK(yb_hnsw.ForEachDeletion(
        [&read_deletions](const vector_index::VectorLSMDeletion& deletion) {
      read_deletions.push_back(deletion);
      return Status::OK();
    }));
    ASSERT_EQ(AsString(read_deletions), AsString(deletions));
  };
  const auto path = YbHnswPath();
  // The instance that saved the file builds its blocks from the builder, not from the footer, and
  // can keep them in the cache.
  for (auto keep_new_blocks_in_cache : {false, true}) {
    SCOPED_TRACE(Format("keep_new_blocks_in_cache: $0", keep_new_blocks_in_cache));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_keep_new_blocks_in_cache) = keep_new_blocks_in_cache;
    YbHnsw imported(metric_, block_cache_);
    ASSERT_OK(imported.Import(*index_, path, &payloads_, deletions));
    ASSERT_NO_FATALS(check_deletions(imported));
  }
  ASSERT_OK(yb_hnsw_->Init(path));
  ASSERT_NO_FATALS(check_deletions(*yb_hnsw_));
  ASSERT_TRUE(ASSERT_RESULT(YbHnswFooterFlags(path)) & kFooterDeletions);
  const auto& header = yb_hnsw_->header();
  ASSERT_EQ(header.num_deletions, deletions.size());
  ASSERT_GE(header.deletion_bits, 8);
  ASSERT_GE(header.deletion_filter_bits, 1);
  if (!num_vectors) {
    ASSERT_EQ(header.dimensions, 0);
    ASSERT_EQ(header.vector_data_size, 0);
    ASSERT_EQ(header.entry, 0);
    ASSERT_EQ(header.max_level, 0);
    ASSERT_EQ(header.max_vectors_per_non_base_block, 0);
    ASSERT_EQ(header.vector_data_block, 0);
    ASSERT_EQ(header.vector_data_amount_per_block, 0);
  }

  auto query_vector = RandomVector();
  if (num_vectors) {
    ASSERT_NO_FATALS(VerifySearch(query_vector, kMaxResults));
  } else {
    auto result = ASSERT_RESULT(
        yb_hnsw_->Search(query_vector.data(), MakeSearchOptions(kMaxResults), context_));
    ASSERT_TRUE(result.empty());
  }
}

// Deletions are saved after the vectors in blocks addressed by the first bits of their vector ids,
// with bloom filters over them.
TEST_F(YbHnswTest, Deletions) {
  TestDeletions(/* num_vectors= */ 100, CommonPrefix::kFalse);
}

// A chunk which received only deletions has no vectors.
TEST_F(YbHnswTest, DeletionsWithoutVectors) {
  TestDeletions(/* num_vectors= */ 0, CommonPrefix::kFalse);
}

// Vector ids which are not random put the deletions into few blocks, and leave the others empty,
// holding only their trailers.
TEST_F(YbHnswTest, DeletionsWithCommonPrefix) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_write_block_checksums) = true;
  TestDeletions(/* num_vectors= */ 100, CommonPrefix::kTrue);
}

// Likewise, with empty blocks that have no trailers.
TEST_F(YbHnswTest, DeletionsWithCommonPrefixWithoutChecksums) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_write_block_checksums) = false;
  TestDeletions(/* num_vectors= */ 100, CommonPrefix::kTrue);
}

void YbHnswTest::TestRaBitQEstimate(vector_index::DistanceKind kind) {
  constexpr size_t kNumVectors = 1000;
  constexpr size_t kNumQueries = 20;

  // Padded to 320 coordinates, which is not a power of 2, so rotation rounds transform different
  // overlapping blocks of 256.
  dimensions_ = 300;
  auto vectors = RandomVectors(kNumVectors);
  RaBitQCentroid centroid(kind, dimensions_);
  for (const auto& vector : vectors) {
    centroid.Add(vector.data());
  }
  RaBitQ rabitq(kind, dimensions_, /* seed= */ 1, centroid.Finish());
  std::vector<std::byte> codes(kNumVectors * rabitq.code_size());
  std::vector<float> buffer;
  for (size_t i = 0; i != kNumVectors; ++i) {
    rabitq.Encode(vectors[i].data(), codes.data() + i * rabitq.code_size(), buffer);
  }

  UsearchMetric metric(CreateMetric(dimensions_, kind));
  RaBitQQuery query;
  // The error is about normal with standard deviation of the bound for epsilon 1, so the bound
  // for 1.9 fails for about 6% of the estimates, and the bound for 4 almost never.
  size_t out_of_bounds = 0;
  size_t out_of_wide_bounds = 0;
  double error_sum = 0;
  double abs_distance_sum = 0;
  for (size_t i = 0; i != kNumQueries; ++i) {
    auto query_vector = RandomVector();
    rabitq.PrepareQuery(query_vector.data(), query);
    for (size_t j = 0; j != kNumVectors; ++j) {
      const auto* code = codes.data() + j * rabitq.code_size();
      auto estimate = rabitq.Estimate(query, code);
      auto exact = metric.Distance(
          pointer_cast<const std::byte*>(query_vector.data()),
          pointer_cast<const std::byte*>(vectors[j].data()));
      auto error = std::abs(estimate - exact);
      out_of_bounds += error > rabitq.ErrorBound(query, code, /* epsilon= */ 1.9f);
      out_of_wide_bounds += error > rabitq.ErrorBound(query, code, /* epsilon= */ 4.0f);
      error_sum += estimate - exact;
      abs_distance_sum += std::abs(exact);
    }
  }
  constexpr auto kTotal = kNumVectors * kNumQueries;
  LOG(INFO) << "Out of bounds: " << out_of_bounds << ", out of wide bounds: "
            << out_of_wide_bounds << " of " << kTotal << ", mean error: " << error_sum / kTotal
            << ", mean distance: " << abs_distance_sum / kTotal;
  ASSERT_GE(out_of_bounds, kTotal * 2 / 100);
  ASSERT_LE(out_of_bounds, kTotal * 10 / 100);
  ASSERT_LE(out_of_wide_bounds, kTotal / 1000);
  // The estimator is unbiased.
  ASSERT_LE(std::abs(error_sum), 0.01 * abs_distance_sum);
}

TEST_F(YbHnswTest, RaBitQEstimateL2) {
  TestRaBitQEstimate(vector_index::DistanceKind::kL2Squared);
}

TEST_F(YbHnswTest, RaBitQEstimateInnerProduct) {
  TestRaBitQEstimate(vector_index::DistanceKind::kInnerProduct);
}

TEST_F(YbHnswTest, RaBitQEstimateCosine) {
  TestRaBitQEstimate(vector_index::DistanceKind::kCosine);
}

void YbHnswTest::TestRaBitQ(vector_index::DistanceKind kind, bool load) {
  constexpr size_t kNumVectors = 10000;
  constexpr size_t kNumSearches = 200;
  constexpr size_t kMaxResults = 10;
  constexpr double kMinRecall = 0.85;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_rabitq) = true;
  dimensions_ = 128;
  InsertRandomVectors(kNumVectors, kind);
  ASSERT_OK(InitYbHnsw(load));
  ASSERT_TRUE(yb_hnsw_->header().rabitq);

  // Compactions read the full vectors.
  {
    SearchCache cache;
    SearchCacheScope scope(cache, *yb_hnsw_);
    for (size_t i = 0; i != kNumVectors; ++i) {
      auto vector_id = cache.GetVectorIdAndPayload(i).first;
      ASSERT_EQ(
          memcmp(cache.CoordinatesPtr(i), IndexVector(vector_id), dimensions_ * sizeof(float)), 0);
    }
    ASSERT_OK(cache.status());
  }

  size_t found = 0;
  size_t expected_found = 0;
  for (size_t i = 0; i != kNumSearches; ++i) {
    auto query_vector = RandomVector();
    auto options = MakeSearchOptions(kMaxResults);
    HnswlibFilter hnswlib_filter(options.filter);
    auto hnswlib_results = index_->searchKnnCloserFirst(
        query_vector.data(), kMaxResults, &hnswlib_filter, options.ef);
    // 1-bit codes separate uniform random vectors poorly, so the estimates need a larger ef.
    options.ef *= 8;
    auto results = ASSERT_RESULT(yb_hnsw_->Search(query_vector.data(), options, context_));
    ASSERT_EQ(results.size(), hnswlib_results.size());
    for (size_t j = 0; j != results.size(); ++j) {
      const auto& result = results[j];
      ASSERT_EQ(result.payload.ToStringBuffer(), PayloadForVector(result.vector_id));
      // Results hold exact distances, in order.
      ASSERT_EQ(result.distance, yb_hnsw_->Distance(
          pointer_cast<const std::byte*>(query_vector.data()),
          pointer_cast<const std::byte*>(IndexVector(result.vector_id))));
      if (j) {
        ASSERT_LE(results[j - 1].distance, result.distance);
      }
      for (const auto& [distance, vector_id, _] : hnswlib_results) {
        if (vector_id == result.vector_id) {
          ++found;
          break;
        }
      }
    }
    expected_found += hnswlib_results.size();
  }
  auto recall = static_cast<double>(found) / expected_found;
  LOG(INFO) << "Recall relative to unquantized search: " << recall;
  ASSERT_GE(recall, kMinRecall);
}

TEST_F(YbHnswTest, RaBitQL2) {
  TestRaBitQ(vector_index::DistanceKind::kL2Squared, /* load= */ false);
}

TEST_F(YbHnswTest, RaBitQInnerProduct) {
  TestRaBitQ(vector_index::DistanceKind::kInnerProduct, /* load= */ false);
}

TEST_F(YbHnswTest, RaBitQCosine) {
  TestRaBitQ(vector_index::DistanceKind::kCosine, /* load= */ false);
}

TEST_F(YbHnswTest, RaBitQPersistence) {
  TestRaBitQ(vector_index::DistanceKind::kL2Squared, /* load= */ true);
}

TEST_F(YbHnswTest, RaBitQWrongMetric) {
  constexpr size_t kNumVectors = 100;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_hnsw_rabitq) = true;
  InsertRandomVectors(kNumVectors, vector_index::DistanceKind::kL2Squared);
  ASSERT_OK(InitYbHnsw(/* load= */ true));
  YbHnsw yb_hnsw(UsearchMetric::Impl(
      dimensions_, unum::usearch::metric_kind_t::ip_k, unum::usearch::scalar_kind_t::f32_k),
      block_cache_);
  auto status = yb_hnsw.Init(YbHnswPath());
  ASSERT_TRUE(status.IsCorruption()) << status;
}

TEST_F(YbHnswTest, Random) {
  TestRandom(false);
}

TEST_F(YbHnswTest, Cache) {
  TestRandom(true);
}

TEST_F(YbHnswTest, ConcurrentCache) {
  TestRandom(true, 4);
}

}  // namespace yb::hnsw
