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

#include <optional>
#include <queue>

#include <boost/container/flat_map.hpp>
#include <boost/range/iterator_range.hpp>

#include "yb/hnsw/rabitq.h"
#include "yb/hnsw/types.h"

#include "yb/rocksdb/util/heap.h"

#include "yb/util/misaligned_ptr.h"
#include "yb/util/result.h"

#include "yb/vector_index/vector_index_fwd.h"
#include "yb/vector_index/distance.h"
#include "yb/vector_index/float_distance.h"
#include "yb/vector_index/hnsw_util.h"
#include "yb/vector_index/vector_lsm_deletions.h"
#include "yb/vector_index/hnswlib_include.h"
#include "yb/vector_index/usearch_include_wrapper_internal.h"

namespace yb {

class Env;
class RandomAccessFile;

} // namespace yb

namespace yb::hnsw {

struct YbHnswVectorData;

// Provides access to a raw bytes data for a single search.
// Could be reused between searches using Bind/Release method.
// After a block fails to load, the error is kept in status(), and no more blocks are loaded:
// accessors return null pointers and empty ranges instead. A search stops after the neighbor list
// it is visiting, and never passes a vector it failed to read to the filter.
class SearchCache {
 public:
  const std::byte* Data(size_t index);

  const Status& status() const {
    return status_;
  }

  void Bind(std::reference_wrapper<const Header> header, FileBlockCache& cache);
  void Release();

  boost::iterator_range<MisalignedPtr<const VectorNo>> GetNeighborsInNonBaseLayer(
    size_t level, size_t vector);
  MisalignedPtr<const YbHnswVectorData> VectorHeader(size_t vector);
  boost::iterator_range<MisalignedPtr<const VectorNo>> GetNeighborsInBaseLayer(
      size_t vector);
  // Returns the vector id and the payload attached to the vector, decoded from the same aux
  // data slice. The payload is an empty slice when there is no payload.
  std::pair<vector_index::VectorId, Slice> GetVectorIdAndPayload(size_t vector);
  const std::byte* CoordinatesPtr(size_t vector);
  // The RaBitQ code of the vector, only for quantized vectors, see Header::rabitq.
  const std::byte* CodePtr(size_t vector);

 private:
  Slice GetVectorDataSlice(size_t vector);
  const std::byte* BlockPtr(
      size_t block, size_t entries_per_block, size_t entry, size_t entry_size);

  const Header* header_ = nullptr;
  FileBlockCache* file_block_cache_ = nullptr;
  std::vector<const std::byte*> blocks_;
  std::vector<size_t> used_blocks_;
  Status status_;
};

class SearchCacheScope {
 public:
  SearchCacheScope(SearchCache& cache, const YbHnsw& hnsw);

  ~SearchCacheScope() {
    cache_.Release();
  }

  SearchCache* operator->() const {
    return &cache_;
  }

  SearchCacheScope(const SearchCacheScope&) = delete;
  void operator=(const SearchCacheScope&) = delete;
 private:
  SearchCache& cache_;
};

struct YbHnswSearchContext {
  using HeapEntry = std::pair<HnswDistanceType, VectorNo>;

  struct HeapEntryCmp {
    bool operator()(const HeapEntry& lhs, const HeapEntry& rhs) const {
      return lhs.first > rhs.first;
    }
  };

  using VisitedSet = unum::usearch::growing_hash_set_gt<VectorNo>;
  using NextQueue = rocksdb::BinaryHeap<HeapEntry, HeapEntryCmp>;
  using Top = rocksdb::BinaryHeap<HeapEntry>;
  using ExtraTop = rocksdb::BinaryHeap<HnswDistanceType>;

  VisitedSet visited;
  Top top;
  ExtraTop extra_top;
  NextQueue next;
  SearchCache search_cache;

  // Used only for RaBitQ quantized vectors.
  RaBitQQuery rabitq_query;
  // Candidates by the lower bound of their distance.
  std::vector<HeapEntry> rerank_candidates;
  // Reranked candidates by their exact distance.
  Top reranked;
};

// The query of a search, with its RaBitQ form when vectors are quantized.
struct YbHnswQuery {
  const std::byte* vector;
  const RaBitQQuery* rabitq;
};

class YbHnswMetric {
 public:
  virtual ~YbHnswMetric() = default;
  virtual HnswDistanceType Distance(const std::byte* lhs, const std::byte* rhs) = 0;

  // The distance of float vectors the metric computes, nullopt for other metrics. Vectors are
  // quantized only for such metrics.
  virtual std::optional<vector_index::DistanceKind> Kind() const = 0;
};

class UsearchMetric : public YbHnswMetric {
 public:
  using Impl = unum::usearch::metric_punned_t;

  explicit UsearchMetric(const Impl& metric) : impl_(metric) {}

  HnswDistanceType Distance(const std::byte* lhs, const std::byte* rhs) override;

  std::optional<vector_index::DistanceKind> Kind() const override;

 private:
  unum::usearch::metric_punned_t impl_;
};

// Distance computed by the shared float distance functions, see vector_index::FloatDistance.
class FloatDistanceMetric : public YbHnswMetric {
 public:
  explicit FloatDistanceMetric(const vector_index::FloatDistance& distance) : distance_(distance) {}

  HnswDistanceType Distance(const std::byte* lhs, const std::byte* rhs) override {
    return distance_(lhs, rhs);
  }

  std::optional<vector_index::DistanceKind> Kind() const override {
    return distance_.kind();
  }

 private:
  const vector_index::FloatDistance distance_;
};

class YbHnsw {
 public:
  using CoordinateType = float;
  using DistanceType = HnswDistanceType;
  using Metric = YbHnswMetric;
  using MetricPtr = std::unique_ptr<Metric>;
  using SearchResult = std::vector<vector_index::VectorWithDistance<DistanceType>>;

  YbHnsw(MetricPtr&& metric, BlockCachePtr block_cache);
  ~YbHnsw();

  // Imports specified index to YbHnsw structure, also storing this structure to disk.
  // payloads provides payloads attached to vectors, stored in the aux data.
  // It is null when the chunk does not store payloads.
  // deletions, sorted by vector id, are stored with the vectors, see Header::deletion_block.
  // The index could be empty when there are deletions.
  Status Import(
    const unum::usearch::index_dense_gt<vector_index::VectorId>& index, const std::string& path,
    const vector_index::VectorPayloadMap* payloads,
    std::span<const vector_index::VectorLSMDeletion> deletions);
  Status Import(
    const HnswlibIndex<DistanceType>& index, const std::string& path,
    const vector_index::VectorPayloadMap* payloads,
    std::span<const vector_index::VectorLSMDeletion> deletions);

  // Initialize YbHnsw from specified file, using block_cache to cache blocks.
  Status Init(const std::string& path);

  Result<SearchResult> Search(
      const std::byte* query_vector, const vector_index::SearchOptions& options,
      YbHnswSearchContext& context) const;

  Result<SearchResult> Search(
      const CoordinateType* query_vector, const vector_index::SearchOptions& options,
      YbHnswSearchContext& context) const {
    return Search(
        pointer_cast<const std::byte*>(query_vector), options, context);
  }

  DistanceType Distance(const std::byte* lhs, const std::byte* rhs) const;

  // Calls f for every deletion, in vector id order, stopping at the first error it returns.
  Status ForEachDeletion(const vector_index::VectorLSMDeletionCallback& f) const;

  const Header& header() const;

 private:
  friend class SearchCacheScope;
  friend class YbHnswDeletionsLookup;

  // Returns the entry vector of the tenant, nullopt when the chunk has no vectors of the tenant or
  // the directory block failed to load, see SearchCache::status().
  std::optional<VectorNo> FindTenantEntry(Slice tenant, SearchCache& cache) const;

  // Checks where the header places coordinates and codes, and prepares rabitq_, see
  // Header::coordinates_block and Header::rabitq.
  Status InitLayout();

  // Searches starting from entry at its level.
  SearchResult SearchFrom(
      const YbHnswQuery& query, VectorNo entry, const vector_index::SearchOptions& options,
      YbHnswSearchContext& context) const;

  size_t VectorLevel(VectorNo vector) const;

  std::pair<VectorNo, DistanceType> SearchInNonBaseLayers(
      const YbHnswQuery& query, VectorNo entry, SearchCache& cache) const;
  void SearchInBaseLayer(
      const YbHnswQuery& query, VectorNo best_vector, DistanceType best_dist,
      const vector_index::SearchOptions& options, YbHnswSearchContext& context) const;
  SearchResult MakeResult(size_t max_results, YbHnswSearchContext& context) const;

  // Replaces the estimated distances of the candidates in context.top with exact ones, computing
  // them only for candidates that could be among the max_results closest by their error bounds.
  void Rerank(const YbHnswQuery& query, size_t max_results, YbHnswSearchContext& context) const;

  // The exact distance, or the estimated one when vectors are quantized.
  DistanceType Distance(const YbHnswQuery& query, size_t vector, SearchCache& cache) const;

  MetricPtr metric_;
  const BlockCachePtr block_cache_;

  Header header_;
  FileBlockCachePtr file_block_cache_;
  std::optional<RaBitQ> rabitq_;
};

// Looks up the deletions of a YbHnsw, see Header::deletion_block. Keeps the blocks it reads until
// destroyed, so a search that looks up many vectors takes each block once.
class YbHnswDeletionsLookup : public vector_index::VectorDeletionsLookupIf {
 public:
  explicit YbHnswDeletionsLookup(const YbHnsw& hnsw);
  ~YbHnswDeletionsLookup();

  YbHnswDeletionsLookup(const YbHnswDeletionsLookup&) = delete;
  void operator=(const YbHnswDeletionsLookup&) = delete;

  // Returns the hybrid time vector_id was deleted at, invalid when it was not deleted.
  Result<HybridTime> Find(const vector_index::VectorId& vector_id) override;

 private:
  Result<const std::byte*> TakeDataBlock(size_t index);

  const Header& header_;
  FileBlockCache* const file_block_cache_;
  // The filter blocks taken, by vector id prefix: every lookup reads one.
  std::vector<const std::byte*> filters_;
  // The data blocks taken, by block index: read only when the filter matches.
  boost::container::flat_map<size_t, const std::byte*> data_blocks_;
};

}  // namespace yb::hnsw
