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

#include "yb/hnsw/hnsw.h"

#include <algorithm>
#include <array>
#include <numeric>
#include <ranges>

#include "usearch/index.hpp"

#include "yb/hnsw/block_writer.h"
#include "yb/hnsw/hnsw_block_cache.h"

#include "yb/rocksdb/filter_policy.h"

#include "yb/util/cast.h"
#include "yb/util/env.h"
#include "yb/util/flags.h"
#include "yb/util/math_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

#include "yb/vector_index/vector_index_if.h"
#include "yb/vector_index/vector_payload_map.h"

using namespace yb::size_literals;

DEFINE_RUNTIME_uint64(yb_hnsw_max_block_size, 64_KB,
    "Individual block max size in YbHnsw vector index");

DEFINE_RUNTIME_bool(yb_hnsw_keep_new_blocks_in_cache, false,
    "Whether to keep new generated blocks in cache after YbHnsw index is built.");

DEFINE_RUNTIME_bool(yb_hnsw_reorder_vectors, true,
    "Whether to number vectors of a new YbHnsw index in BFS order of its layers, so vectors "
    "visited together by a search are stored in the same blocks.");

DEFINE_RUNTIME_PREVIEW_bool(yb_hnsw_rabitq, true,
    "Whether to quantize the vectors of new YbHnsw vector index chunks with 1-bit RaBitQ codes. "
    "A search of such a chunk walks the graph by estimated distances and computes exact distances "
    "only for candidates that could be among the results. Chunks keep the full vectors. Older "
    "releases cannot read such chunks, so do not enable it before an upgrade is finalized.");

DEFINE_RUNTIME_double(yb_hnsw_rabitq_rerank_epsilon, 1.9,
    "Confidence factor of the RaBitQ distance error bound. A search of quantized YbHnsw vectors "
    "computes the exact distance of every candidate whose estimated distance, minus this many "
    "error units, is less than the distance of its current last result. Higher values trade "
    "speed for recall.");

DEFINE_test_flag(double, yb_hnsw_rabitq_ef_multiplier, 2.0,
    "Multiplier of ef in searches of quantized YbHnsw vector index chunks.");

DEFINE_RUNTIME_AUTO_bool(yb_hnsw_separate_coordinates, kExternal, false, true,
    "Keep the coordinates of new YbHnsw vector index chunks in their own blocks instead of the "
    "vector data, footer flag 0x20. Quantized chunks always do. Older releases cannot read such "
    "chunks.");

#define YB_MISALIGNED_STORE(ptr, type, field, value) \
  MisalignedAssign<decltype(type::field)>(ptr, offsetof(type, field), value)

#define YB_MISALIGNED_PTR(ptr, type, field) \
  MakeMisalignedPtr<decltype(type::field)>(ptr, offsetof(type, field))

namespace yb::hnsw {

struct YbHnswVectorData {
  uint32_t base_layer_neighbors_block;
  uint16_t base_layer_neighbors_begin;
  uint16_t base_layer_neighbors_end;
  uint32_t aux_data_block;
  uint32_t aux_data_begin;
  uint32_t aux_data_end;
  std::byte coordinates[];
};

using VectorNoPtr = MisalignedPtr<const VectorNo>;
using NeighborsType = std::ranges::subrange<VectorNoPtr, VectorNoPtr>;

class YbHnswIndexAdapter {
 public:
  // payloads is null when the chunk does not store payloads.
  explicit YbHnswIndexAdapter(const vector_index::VectorPayloadMap* payloads)
      : payloads_(payloads) {}

  virtual size_t Size() = 0;
  virtual size_t Entry() = 0;
  virtual Header MakeHeader() = 0;

  virtual int16_t NodeLevel(size_t index) = 0;
  virtual vector_index::VectorId NodeKey(size_t index) = 0;
  virtual void NodeCoordinates(size_t index, void* out) = 0;
  virtual NeighborsType Neighbors(size_t index, size_t level) = 0;
  virtual NeighborsType NeighborsBase(size_t index) = 0;

  // Returns tenants with the indexes of their entry vectors, empty when vectors have no tenants.
  virtual std::vector<std::pair<Slice, size_t>> TenantEntries() = 0;

  // Returns the payload attached to the vector, empty slice when the chunk does not store
  // payloads. index is the implementation-assigned slot of the vector, matching the payload map
  // indexing.
  Result<Slice> NodePayload(size_t index) {
    if (!payloads_) {
      return Slice();
    }
    return payloads_->Get(index);
  }

  virtual ~YbHnswIndexAdapter() = default;

 private:
  const vector_index::VectorPayloadMap* payloads_;
};

namespace {

using VectorData = YbHnswVectorData;

template <class Type>
void MisalignedAssign(void* ptr, size_t offset, const Type& value) {
  memcpy(pointer_cast<std::byte*>(ptr) + offset, &value, sizeof(value));
}

template<class T>
MisalignedPtr<const T> MakeMisalignedPtr(const std::byte* ptr, size_t offset) {
  return MisalignedPtr<const T>(ptr + offset);
}

template<class T, class S>
MisalignedPtr<const T> MakeMisalignedPtr(MisalignedPtr<S> ptr, size_t offset) {
  return MisalignedPtr<const T>(ptr.raw() + offset);
}

using NeighborsRefType = uint16_t;

constexpr auto kNeighborsRefSize = sizeof(NeighborsRefType);
constexpr auto kNeighborSize = sizeof(VectorNo);

// Block of tenants ordered by tenant with their entry vectors: number of entries (uint32), end
// offset of every entry (uint32), entries. An entry is the tenant followed by its entry vector.
class TenantDirectoryBlock {
 public:
  explicit TenantDirectoryBlock(const std::byte* data)
      : size_(Load<uint32_t, HnswEndian>(data)),
        ends_(data + sizeof(uint32_t)),
        entries_(ends_ + size_ * sizeof(uint32_t)) {}

  Slice tenant(size_t index) const {
    return Slice(entries_ + Begin(index), entries_ + End(index) - sizeof(VectorNo));
  }

  VectorNo entry(size_t index) const {
    return Load<VectorNo, HnswEndian>(entries_ + End(index) - sizeof(VectorNo));
  }

  // Returns the entry vector of the tenant, nullopt when the block has no such tenant.
  std::optional<VectorNo> Find(Slice tenant) const {
    auto indexes = std::views::iota(size_t{0}, size_);
    auto it = std::ranges::lower_bound(
        indexes, tenant, {}, [this](size_t index) { return this->tenant(index); });
    if (it == indexes.end() || this->tenant(*it) != tenant) {
      return std::nullopt;
    }
    return entry(*it);
  }

 private:
  size_t Begin(size_t index) const {
    return index ? End(index - 1) : 0;
  }

  size_t End(size_t index) const {
    return Load<uint32_t, HnswEndian>(ends_ + index * sizeof(uint32_t));
  }

  const size_t size_;
  const std::byte* const ends_;
  const std::byte* const entries_;
};

size_t CalcMaxVectorsPerLayerBlock(size_t max_block_size, size_t connectivity) {
  size_t max_vector_size = kNeighborsRefSize + connectivity * kNeighborSize;
  auto result = std::min<size_t>(
      std::numeric_limits<NeighborsRefType>::max() + 1ULL,
      max_block_size / max_vector_size);
  VLOG_WITH_FUNC(4)
      << "max_block_size: " << max_block_size << ", connectivity: " << connectivity
      << ", max_vector_size: " << max_vector_size << ", result: " << result;
  return result;
}

// Limits the number of blocks of the deletions, see Header::deletion_bits.
constexpr size_t kMaxDeletionBits = 24;

// Returns the first `bits` bits of the vector id, see Header::deletion_bits.
size_t VectorIdPrefix(Slice vector_id, size_t bits) {
  return bits ? BigEndian::Load32(vector_id.data()) >> (32 - bits) : 0;
}

// Returns the number of the first vector id bits that split num_entries random vector ids into
// groups of up to group_size.
size_t VectorIdPrefixBits(size_t num_entries, size_t group_size) {
  size_t result = 0;
  while (result < kMaxDeletionBits && (num_entries >> result) > group_size) {
    ++result;
  }
  return result;
}

// Returns the size of a deletion entry, see Header::deletion_bits.
size_t DeletionEntrySize(size_t deletion_bits) {
  return sizeof(vector_index::VectorId) - deletion_bits / 8 + sizeof(uint64_t);
}

Status CheckDeletionBlockSize(size_t block, size_t block_size, size_t entry_size) {
  SCHECK_EQ(block_size % entry_size, 0, Corruption,
            Format("Deletion block $0 does not hold whole entries of $1 bytes", block, entry_size));
  return Status::OK();
}

// Returns the number of fixed size entries per block that spreads num_entries evenly across
// blocks of up to max_block_size bytes.
size_t EntriesPerBlock(size_t entry_size, size_t num_entries, size_t max_block_size) {
  size_t num_blocks = ceil_div(entry_size * num_entries, max_block_size);
  size_t result = std::max<size_t>(1, num_entries / num_blocks);
  while (result > 1 && result * entry_size > max_block_size) {
    --result;
  }
  return result;
}

void InitVectorDataAmountPerBlock(Header& header, size_t size) {
  header.vector_data_amount_per_block = EntriesPerBlock(
      header.vector_data_size, size, header.max_block_size);
}

class YbHnswBuilder {
 public:
  using CoordinateType = float;

  // Vectors are quantized with RaBitQ for rabitq_kind distance, unless it is nullopt.
  YbHnswBuilder(
      YbHnswIndexAdapter& inspector,
      BlockCache& block_cache, const std::string& path,
      std::span<const vector_index::VectorLSMDeletion> deletions,
      std::optional<vector_index::DistanceKind> rabitq_kind)
      : inspector_(inspector), block_cache_(block_cache), path_(path), deletions_(deletions),
        rabitq_kind_(rabitq_kind) {}

  Result<std::pair<FileBlockCachePtr, Header>> Build() {
    size_ = inspector_.Size();
    if (size_) {
      header_ = inspector_.MakeHeader();
      PrepareVectors();
      if (rabitq_kind_) {
        PrepareRaBitQ();
      }
      if (rabitq_kind_ || FLAGS_yb_hnsw_separate_coordinates) {
        SeparateCoordinates();
      }
    } else {
      // Only deletions, see YbHnsw::Import.
      SCHECK(!deletions_.empty(), InvalidArgument, "Neither vectors nor deletions");
      header_.max_block_size = FLAGS_yb_hnsw_max_block_size;
      header_.layers.resize(1);
    }
    VLOG_WITH_FUNC(4) << "Size: " << size_ << ", header: " << header_.ToString();

    auto tmp_path = path_ + ".tmp";
    RETURN_NOT_OK(block_cache_.env().NewWritableFile(tmp_path, &out_));
    if (size_) {
      RETURN_NOT_OK(BuildAuxilaryDataBlocks());
      RETURN_NOT_OK(BuildNonBaseLayers());
      RETURN_NOT_OK(BuildBaseLayer());
      RETURN_NOT_OK(BuildVectorDataBlocks());
      RETURN_NOT_OK(BuildTenantDirectoryBlocks());
      RETURN_NOT_OK(BuildRaBitQBlocks());
      RETURN_NOT_OK(BuildCoordinateBlocks());
    }
    RETURN_NOT_OK(BuildDeletionBlocks());
    RETURN_NOT_OK(FlushBlock());
    RETURN_NOT_OK(WriteFooter());
    RETURN_NOT_OK(out_->Sync());
    RETURN_NOT_OK(out_->Close());
    out_.reset();
    RETURN_NOT_OK(block_cache_.env().RenameFile(tmp_path, path_));
    std::unique_ptr<RandomAccessFile> file;
    RETURN_NOT_OK(block_cache_.env().NewRandomAccessFile(path_, &file));
    auto file_block_cache = std::make_unique<FileBlockCache>(
        block_cache_, std::move(file), &builder_);
    return std::pair(std::move(file_block_cache), header_);
  }

 private:
  Status WriteFooter() {
    auto buffer = builder_.MakeFooter(header_);
    return out_->Append(buffer.AsSlice());
  }

  // Returns adapter indexes in decreasing height order, keeping index order for the same height.
  std::vector<size_t> SortByHeight() {
    // Number of vectors of each height, then start of each height group.
    std::vector<size_t> group_start(header_.max_level + 2);
    for (size_t i = 0; i != size_; ++i) {
      ++group_start[header_.max_level - make_unsigned(inspector_.NodeLevel(i)) + 1];
    }
    std::partial_sum(group_start.begin(), group_start.end(), group_start.begin());
    std::vector<size_t> result(size_);
    for (size_t i = 0; i != size_; ++i) {
      result[group_start[header_.max_level - make_unsigned(inspector_.NodeLevel(i))]++] = i;
    }
    return result;
  }

  // Returns adapter indexes in BFS order of each layer from top to bottom. Vectors of upper
  // layers seed the BFS of lower layers, so vectors come in decreasing height order.
  // by_height is the result of SortByHeight.
  std::vector<size_t> LayersBfsOrder(const std::vector<size_t>& by_height) {
    std::vector<bool> visited(size_);
    std::vector<size_t> result;
    result.reserve(size_);
    auto it = by_height.begin();
    for (auto level = header_.max_level + 1; level-- > 0;) {
      // result is also the BFS queue.
      size_t pos = 0;
      auto bfs = [this, &visited, &result, &pos, level] {
        for (; pos != result.size(); ++pos) {
          auto neighbors = level ? inspector_.Neighbors(result[pos], level)
                                 : inspector_.NeighborsBase(result[pos]);
          for (auto neighbor : neighbors) {
            if (!visited[neighbor]) {
              DCHECK_EQ(make_unsigned(inspector_.NodeLevel(neighbor)), level);
              visited[neighbor] = true;
              result.push_back(neighbor);
            }
          }
        }
      };
      bfs();
      // Vectors of this height not reachable from vectors added so far.
      for (; it != by_height.end() && make_unsigned(inspector_.NodeLevel(*it)) == level; ++it) {
        if (!visited[*it]) {
          visited[*it] = true;
          result.push_back(*it);
          bfs();
        }
      }
    }
    DCHECK(it == by_height.end());
    return result;
  }

  void PrepareVectors() {
    header_.layers.resize(header_.max_level + 1);
    vectors_.reserve(size_);
    // Upper layers are prefixes of vector numbers, so higher vectors go first.
    auto order = SortByHeight();
    if (FLAGS_yb_hnsw_reorder_vectors) {
      order = LayersBfsOrder(order);
    }
    for (size_t index : order) {
      const auto level = inspector_.NodeLevel(index);
      DCHECK_BETWEEN(level, 0, header_.layers.size() - 1);
      vectors_.push_back(BuildingVectorData {
        .height = make_unsigned(level),
        .index = index,
        .data = {},
      });
      ++header_.layers[level].size;
    }
    for (size_t level = header_.max_level; level > 0; --level) {
      header_.layers[level - 1].size += header_.layers[level].size;
    }
    DCHECK(std::ranges::is_sorted(vectors_, std::ranges::greater(), &BuildingVectorData::height));
  }

  // Computes the centroid and sets the header fields of RaBitQ quantization, see Header::rabitq.
  void PrepareRaBitQ() {
    coordinates_.resize(header_.dimensions);
    RaBitQCentroid centroid(*rabitq_kind_, header_.dimensions);
    for (const auto& v : vectors_) {
      inspector_.NodeCoordinates(v.index, coordinates_.data());
      centroid.Add(coordinates_.data());
    }
    auto& rabitq_header = header_.rabitq.emplace();
    rabitq_header.distance_kind = std::to_underlying(*rabitq_kind_);
    rabitq_header.seed = RandomUniformInt<uint64_t>();
    rabitq_header.centroid = centroid.Finish();
    rabitq_.emplace(*rabitq_kind_, header_.dimensions, rabitq_header.seed, rabitq_header.centroid);
    rabitq_header.code_amount_per_block = EntriesPerBlock(
        rabitq_->code_size(), size_, header_.max_block_size);
  }

  // Moves the coordinates out of the vector data, see Header::coordinates_block.
  void SeparateCoordinates() {
    header_.coordinates_amount_per_block = EntriesPerBlock(
        CoordinatesSize(), size_, header_.max_block_size);
    header_.vector_data_size = sizeof(VectorData);
    InitVectorDataAmountPerBlock(header_, size_);
  }

  size_t CoordinatesSize() const {
    return header_.dimensions * sizeof(CoordinateType);
  }

  // Writes an entry of entry_size bytes for every vector, entries_per_block per block, starting at
  // the next block. write_entry(vector, out) fills an entry.
  template <class WriteEntry>
  Status BuildFixedSizeBlocks(
      size_t entry_size, size_t entries_per_block, const WriteEntry& write_entry) {
    BlockWriter writer;
    size_t left_vectors_in_block = 0;
    size_t left_vectors = vectors_.size();
    for (auto& v : vectors_) {
      if (left_vectors_in_block == 0) {
        left_vectors_in_block = std::min(entries_per_block, left_vectors);
        left_vectors -= left_vectors_in_block;
        writer = VERIFY_RESULT(StartNewBlock(left_vectors_in_block * entry_size));
      }
      --left_vectors_in_block;
      write_entry(v, writer.Prepare(entry_size));
    }
    return Status::OK();
  }

  Status BuildVectorDataBlocks() {
    header_.vector_data_block = NextBlockId();
    return BuildFixedSizeBlocks(
        header_.vector_data_size, header_.vector_data_amount_per_block,
        [this](const BuildingVectorData& v, std::byte* data) {
      memcpy(data, &v.data, sizeof(VectorData));
      if (!header_.coordinates_amount_per_block) {
        inspector_.NodeCoordinates(v.index, data + offsetof(VectorData, coordinates));
      }
    });
  }

  // Writes the codes of quantized vectors, see Header::rabitq.
  Status BuildRaBitQBlocks() {
    if (!rabitq_) {
      return Status::OK();
    }
    auto& rabitq_header = *header_.rabitq;
    rabitq_header.code_block = NextBlockId();
    return BuildFixedSizeBlocks(
        rabitq_->code_size(), rabitq_header.code_amount_per_block,
        [this](const BuildingVectorData& v, std::byte* data) {
      inspector_.NodeCoordinates(v.index, coordinates_.data());
      rabitq_->Encode(coordinates_.data(), data, encode_buffer_);
    });
  }

  // Writes the coordinates kept out of the vector data, see Header::coordinates_block.
  Status BuildCoordinateBlocks() {
    if (!header_.coordinates_amount_per_block) {
      return Status::OK();
    }
    header_.coordinates_block = NextBlockId();
    return BuildFixedSizeBlocks(
        CoordinatesSize(), header_.coordinates_amount_per_block,
        [this](const BuildingVectorData& v, std::byte* data) {
      inspector_.NodeCoordinates(v.index, data);
    });
  }

  // Writes the entry vector of every tenant into tenant directory blocks ordered by tenant, see
  // Header::tenant_directory_block.
  Status BuildTenantDirectoryBlocks() {
    auto tenants = inspector_.TenantEntries();
    if (tenants.empty()) {
      return Status::OK();
    }
    std::ranges::sort(tenants, {}, &std::pair<Slice, size_t>::first);
    std::vector<std::pair<Slice, VectorNo>> entries;
    size_t block_size = 0;
    header_.tenant_directory_block = NextBlockId();
    auto flush = [this, &entries, &block_size]() -> Status {
      if (header_.num_tenant_directory_blocks++) {
        header_.tenant_directory_boundaries.push_back(entries.front().first.ToBuffer());
      }
      RETURN_NOT_OK(WriteTenantDirectoryBlock(entries, block_size));
      entries.clear();
      return Status::OK();
    };
    for (const auto& [tenant, index] : tenants) {
      auto entry_size = TenantDirectoryEntrySize(tenant);
      if (!entries.empty() && block_size + entry_size > header_.max_block_size) {
        RETURN_NOT_OK(flush());
      }
      if (entries.empty()) {
        block_size = sizeof(uint32_t);
      }
      block_size += entry_size;
      entries.emplace_back(tenant, slot_map_[index]);
    }
    return flush();
  }

  static size_t TenantDirectoryEntrySize(Slice tenant) {
    return sizeof(uint32_t) + tenant.size() + sizeof(VectorNo);
  }

  Status WriteTenantDirectoryBlock(
      const std::vector<std::pair<Slice, VectorNo>>& entries, size_t size) {
    auto ends_writer = VERIFY_RESULT(StartNewBlock(size));
    ends_writer.Append<uint32_t>(narrow_cast<uint32_t>(entries.size()));
    auto entries_writer = ends_writer.Split(entries.size() * sizeof(uint32_t));
    uint32_t end = 0;
    for (const auto& [tenant, entry] : entries) {
      entries_writer.AppendBytes(tenant);
      entries_writer.Append<VectorNo>(entry);
      end += narrow_cast<uint32_t>(tenant.size() + sizeof(VectorNo));
      ends_writer.Append<uint32_t>(end);
    }
    return Status::OK();
  }

  // Writes the deletions into blocks addressed by the first bits of their vector ids, see
  // Header::deletion_bits, and their bloom filters likewise.
  Status BuildDeletionBlocks() {
    if (deletions_.empty()) {
      return Status::OK();
    }
    // Unsorted deletions would be left out of their blocks, or break the search in a block.
    SCHECK(std::ranges::is_sorted(deletions_, {}, &vector_index::VectorLSMDeletion::vector_id),
           InvalidArgument, "Deletions are not sorted by vector id");
    header_.num_deletions = deletions_.size();
    header_.deletion_bits = VectorIdPrefixBits(
        deletions_.size(), header_.max_block_size / DeletionEntrySize(/* deletion_bits= */ 0));
    const auto skipped_bytes = header_.deletion_bits / 8;
    const auto entry_size = DeletionEntrySize(header_.deletion_bits);
    header_.deletion_block = NextBlockId();
    auto it = deletions_.begin();
    for (size_t prefix = 0; prefix != size_t{1} << header_.deletion_bits; ++prefix) {
      auto end = std::find_if(it, deletions_.end(), [this, prefix](const auto& deletion) {
        return VectorIdPrefix(deletion.vector_id.AsSlice(), header_.deletion_bits) != prefix;
      });
      auto writer = VERIFY_RESULT(StartNewBlock((end - it) * entry_size));
      for (; it != end; ++it) {
        writer.AppendBytes(it->vector_id.AsSlice().WithoutPrefix(skipped_bytes));
        writer.Append<uint64_t>(it->hybrid_time.ToUint64());
      }
    }

    // The fixed size filter blocks of the regular DB.
    const auto filter_bits = header_.max_block_size * 8;
    constexpr auto kFilterErrorRate = rocksdb::FilterPolicy::kDefaultFixedSizeFilterErrorRate;
    std::unique_ptr<const rocksdb::FilterPolicy> policy(rocksdb::NewFixedSizeFilterPolicy(
        filter_bits, kFilterErrorRate, /* logger= */ nullptr));
    header_.deletion_filter_bits = VectorIdPrefixBits(
        deletions_.size(), rocksdb::FixedSizeFilterMaxKeys(filter_bits, kFilterErrorRate));
    header_.deletion_filter_block = NextBlockId();
    it = deletions_.begin();
    for (size_t prefix = 0; prefix != size_t{1} << header_.deletion_filter_bits; ++prefix) {
      std::unique_ptr<rocksdb::FilterBitsBuilder> filter(policy->GetFilterBitsBuilder());
      for (; it != deletions_.end() &&
             VectorIdPrefix(it->vector_id.AsSlice(), header_.deletion_filter_bits) == prefix;
           ++it) {
        filter->AddKey(it->vector_id.AsSlice());
      }
      std::unique_ptr<const char[]> buffer;
      auto contents = filter->Finish(&buffer);
      if (!prefix) {
        header_.deletion_filter_size = contents.size();
      }
      SCHECK_EQ(
          contents.size(), header_.deletion_filter_size, IllegalState,
          "Fixed size filter blocks of different sizes");
      auto writer = VERIFY_RESULT(StartNewBlock(contents.size()));
      writer.AppendBytes(contents);
    }
    return Status::OK();
  }

  Status BuildAuxilaryDataBlocks() {
    slot_map_.resize(size_);

    std::vector<size_t> aux_data_block_sizes;
    {
      VectorNo idx = 0;
      size_t aux_data_size = 0;
      size_t aux_data_block = NextBlockId();
      for (auto& v  : vectors_) {
        // Aux data of a vector is its id followed by the attached payload (see SearchCache).
        size_t vector_aux_data_size =
            sizeof(vector_index::VectorId) + VERIFY_RESULT(inspector_.NodePayload(v.index)).size();
        // A vector whose aux data does not fit into a block gets a larger block of its own.
        if (aux_data_size && aux_data_size + vector_aux_data_size > header_.max_block_size) {
          aux_data_block_sizes.push_back(aux_data_size);
          aux_data_size = 0;
          ++aux_data_block;
        }

        v.data.aux_data_block = narrow_cast<uint32_t>(aux_data_block);
        v.data.aux_data_begin = narrow_cast<uint32_t>(aux_data_size);
        aux_data_size += vector_aux_data_size;
        v.data.aux_data_end = narrow_cast<uint32_t>(aux_data_size);

        slot_map_[v.index] = idx++;
      }
      aux_data_block_sizes.push_back(aux_data_size);
    }

    header_.entry = slot_map_[inspector_.Entry()];

    VLOG_WITH_FUNC(4) << "aux_data_block_sizes: " << AsString(aux_data_block_sizes);

    size_t current_aux_data_block = 0;
    BlockWriter writer;

    for (const auto& v : vectors_) {
      if (!writer.SpaceLeft()) {
        writer = VERIFY_RESULT(StartNewBlock(aux_data_block_sizes[current_aux_data_block++]));
      }
      vector_index::VectorId key = inspector_.NodeKey(v.index);
      writer.AppendBytes(key.data(), sizeof(vector_index::VectorId));
      auto payload = VERIFY_RESULT(inspector_.NodePayload(v.index));
      if (!payload.empty()) {
        writer.AppendBytes(payload.data(), payload.size());
      }
    }

    return Status::OK();
  }

  Status BuildNonBaseLayers() {
    for (size_t level = header_.max_level; level > 0; --level) {
      auto max_vectors_per_block = header_.max_vectors_per_non_base_block;
      auto& layer = header_.layers[level];

      VLOG_WITH_FUNC(4)
          << "level: " << level << ", max_vectors_per_block: " << max_vectors_per_block
          << ", layer: " << AsString(layer);

      size_t block_neighbors = 0;
      size_t block_start = 0;
      size_t block_stop = std::min(max_vectors_per_block, layer.size);
      layer.block = NextBlockId();
      for (size_t i = 0;;) {
        block_neighbors += inspector_.Neighbors(vectors_[i].index, level).size();
        ++i;
        if (i != block_stop) {
          continue;
        }
        VLOG_WITH_FUNC(4)
            << "level: " << level << ", block_start: " << block_start << ", block_stop: "
            << block_stop << ", block_neighbors: " << block_neighbors;

        auto refs_size = (block_stop - block_start) * kNeighborsRefSize;
        auto refs_writer = VERIFY_RESULT(StartNewBlock(
            refs_size + block_neighbors * kNeighborSize));
        auto neighbors_writer = refs_writer.Split(refs_size);
        for (size_t j = block_start; j != block_stop; ++j) {
          auto vector_neighbors = inspector_.Neighbors(vectors_[j].index, level);

          for (auto neighbor : vector_neighbors) {
            DCHECK_LT(neighbor, size_);;
            neighbors_writer.Append(slot_map_[neighbor]);
          }

          refs_writer.Append<NeighborsRefType>(
              (neighbors_writer.out() - refs_writer.end()) / kNeighborSize);
        }

        if (block_stop == layer.size) {
          layer.last_block_vectors_amount = block_stop - block_start;
          break;
        }
        ++layer.last_block_index;
        block_start = block_stop;
        block_stop = std::min(block_stop + max_vectors_per_block, layer.size);
        block_neighbors = 0;
      }
    }

    return Status::OK();
  }

  Status BuildBaseLayer() {
    auto& layer = header_.layers[0];

    VLOG_WITH_FUNC(4) << AsString(layer);

    layer.block = NextBlockId();
    VectorNo block_start = 0;
    size_t block_neighbors = 0;
    for (VectorNo i = 0; i != layer.size; ++i) {
      size_t vector_neighbors = inspector_.NeighborsBase(vectors_[i].index).size();
      block_neighbors += vector_neighbors;
      if (block_neighbors * kNeighborSize > header_.max_block_size) {
        RETURN_NOT_OK(FlushBaseLayer(block_start, i, block_neighbors - vector_neighbors));
        block_neighbors = vector_neighbors;
        block_start = i;
      }
    }
    return FlushBaseLayer(block_start, narrow_cast<VectorNo>(layer.size), block_neighbors);
  }

  Status FlushBaseLayer(VectorNo start, VectorNo stop, size_t block_neighbors) {
    DCHECK_NE(start, stop); // block should not be empty.
    auto block_id = NextBlockId();
    auto writer = VERIFY_RESULT(StartNewBlock(
        std::max<size_t>(block_neighbors, 1) * kNeighborSize));
    size_t neighbors_offset = 0;
    for (size_t j = start; j != stop; ++j) {
      auto neighbors = inspector_.NeighborsBase(vectors_[j].index);
      auto& data = vectors_[j].data;
      data.base_layer_neighbors_block = narrow_cast<uint32_t>(block_id);
      data.base_layer_neighbors_begin = neighbors_offset;
      neighbors_offset += neighbors.size();
      data.base_layer_neighbors_end = neighbors_offset;
      for (auto neighbor : neighbors) {
        DCHECK_LT(neighbor, size_);;
        writer.Append(slot_map_[neighbor]);
      }
    }
    if (block_neighbors == 0) {
      writer.Append(static_cast<VectorNo>(0));
    }
    return Status::OK();
  }

  size_t NextBlockId() const {
    return num_blocks_;
  }

  Result<BlockWriter> StartNewBlock(size_t size) {
    RETURN_NOT_OK(FlushBlock());
    current_block_.Allocate(size + (builder_.has_block_trailers() ? kBlockTrailerSize : 0));
    ++num_blocks_;
    auto* data = current_block_.data.get();
    return BlockWriter(data, data + size);
  }

  Status FlushBlock() {
    if (num_blocks_ == 0) {
      return Status::OK();
    }
    if (builder_.has_block_trailers()) {
      WriteBlockTrailer(current_block_);
    }
    RETURN_NOT_OK(out_->Append(Slice(current_block_.AsSlice())));
    if (!FLAGS_yb_hnsw_keep_new_blocks_in_cache) {
      current_block_.data.reset();
    }
    builder_.Add(std::move(current_block_));
    return Status::OK();
  }

  struct BuildingVectorData {
    size_t height;
    size_t index;
    YbHnswVectorData data;
  };

  YbHnswIndexAdapter& inspector_;
  BlockCache& block_cache_;
  const std::string path_;
  const std::span<const vector_index::VectorLSMDeletion> deletions_;
  const std::optional<vector_index::DistanceKind> rabitq_kind_;
  Header header_;
  size_t num_blocks_ = 0;
  DataBlock current_block_;
  FileBlockCacheBuilder builder_;
  std::unique_ptr<WritableFile> out_;
  size_t size_ = 0;
  std::vector<BuildingVectorData> vectors_;
  std::vector<VectorNo> slot_map_;
  std::optional<RaBitQ> rabitq_;
  std::vector<CoordinateType> coordinates_;
  std::vector<float> encode_buffer_;
};

std::optional<vector_index::DistanceKind> RaBitQKind(const YbHnswMetric& metric) {
  return FLAGS_yb_hnsw_rabitq ? metric.Kind() : std::nullopt;
}

} // namespace

class YbHnswUsearchIndexAdapter : public YbHnswIndexAdapter {
 public:
  YbHnswUsearchIndexAdapter(
      std::reference_wrapper<const unum::usearch::index_dense_gt<vector_index::VectorId>> index,
      const vector_index::VectorPayloadMap* payloads)
      : YbHnswIndexAdapter(payloads), index_(index) {}

  size_t Size() override {
    return index_.size();
  }

  size_t Entry() override {
    return index_.impl().entry_slot();
  }

  Header MakeHeader() override {
    Header result;
    result.max_block_size = FLAGS_yb_hnsw_max_block_size;
    result.dimensions = index_.dimensions();
    result.vector_data_size = index_.bytes_per_vector() + sizeof(VectorData);
    result.entry = narrow_cast<VectorNo>(index_.impl().entry_slot());
    InitVectorDataAmountPerBlock(result, index_.size());
    result.max_level = index_.impl().max_level();
    const auto& index_config = index_.config();
    result.config.connectivity_base = index_config.connectivity_base;
    result.config.connectivity = index_config.connectivity;

    result.max_vectors_per_non_base_block = CalcMaxVectorsPerLayerBlock(
        result.max_block_size, result.config.connectivity);

    return result;
  }

  int16_t NodeLevel(size_t index) override {
    return index_.impl().node_at_(index).level();
  }

  vector_index::VectorId NodeKey(size_t index) override {
    return index_.impl().node_at_(index).key();
  }

  void NodeCoordinates(size_t index, void* out) override {
    index_.get(NodeKey(index), pointer_cast<float*>(out));
  }

  NeighborsType Neighbors(size_t index, size_t level) override {
    auto neighbors = index_.impl().neighbors_(index_.impl().node_at_(index), level);
    return NeighborsType(NodePtr(neighbors.cbegin()), NodePtr(neighbors.cend()));
  }

  NeighborsType NeighborsBase(size_t index) override {
    auto neighbors = index_.impl().neighbors_base_(index_.impl().node_at_(index));
    return NeighborsType(NodePtr(neighbors.cbegin()), NodePtr(neighbors.cend()));
  }

  std::vector<std::pair<Slice, size_t>> TenantEntries() override {
    return {};
  }

 private:
  static VectorNoPtr NodePtr(
      unum::usearch::misaligned_ptr_gt<const unum::usearch::default_slot_t> ptr) {
    return VectorNoPtr(pointer_cast<const std::byte*>((*ptr).ptr()));
  }

  const unum::usearch::index_dense_gt<vector_index::VectorId>& index_;
};

SearchCacheScope::SearchCacheScope(SearchCache& cache, const YbHnsw& hnsw) : cache_(cache) {
  cache.Bind(hnsw.header_, *hnsw.file_block_cache_);
}

YbHnsw::YbHnsw(MetricPtr&& metric, BlockCachePtr block_cache)
    : metric_(std::move(metric)), block_cache_(std::move(block_cache)) {
}

YbHnsw::~YbHnsw() = default;

Status YbHnsw::Import(
    const unum::usearch::index_dense_gt<vector_index::VectorId>& index, const std::string& path,
    const vector_index::VectorPayloadMap* payloads,
    std::span<const vector_index::VectorLSMDeletion> deletions) {
  YbHnswUsearchIndexAdapter inspector(index, payloads);
  YbHnswBuilder builder(inspector, *block_cache_, path, deletions, RaBitQKind(*metric_));
  std::tie(file_block_cache_, header_) = VERIFY_RESULT(builder.Build());
  return InitLayout();
}

class YbHnswHnswlibIndexAdapter : public YbHnswIndexAdapter {
 public:
  YbHnswHnswlibIndexAdapter(
      std::reference_wrapper<const HnswlibIndex<YbHnsw::DistanceType>> index,
      const vector_index::VectorPayloadMap* payloads)
      : YbHnswIndexAdapter(payloads), index_(index) {}

  size_t Size() override {
    return index_.getCurrentElementCount();
  }

  size_t Entry() override {
    return index_.enterpoint_node_;
  }

  Header MakeHeader() override {
    Header result;
    result.max_block_size = FLAGS_yb_hnsw_max_block_size;
    result.dimensions = index_.data_size_ / sizeof(YbHnswBuilder::CoordinateType);
    result.vector_data_size = index_.data_size_ + sizeof(VectorData);
    InitVectorDataAmountPerBlock(result, index_.getCurrentElementCount());
    result.max_level = index_.getMaxLevel();
    result.config.connectivity_base = index_.maxM_;
    result.config.connectivity = index_.maxM0_;

    result.max_vectors_per_non_base_block = CalcMaxVectorsPerLayerBlock(
        result.max_block_size, result.config.connectivity);

    return result;
  }

  int16_t NodeLevel(size_t index) override {
    return index_.element_levels_[index];
  }

  vector_index::VectorId NodeKey(size_t index) override {
    return index_.getExternalLabel(CastIndex(index));
  }

  void NodeCoordinates(size_t index, void* out) override {
    memcpy(out, index_.getDataByInternalId(CastIndex(index)), index_.data_size_);
  }

  NeighborsType Neighbors(size_t index, size_t level) override {
    return MakeNeighbors(index_.get_linklist(CastIndex(index), narrow_cast<int>(level)));
  }

  NeighborsType NeighborsBase(size_t index) override {
    return MakeNeighbors(index_.get_linklist0(CastIndex(index)));
  }

  std::vector<std::pair<Slice, size_t>> TenantEntries() override {
    std::vector<std::pair<Slice, size_t>> result;
    for (auto [tenant, entry] : index_.getTenantEntries()) {
      result.emplace_back(Slice(tenant), entry);
    }
    return result;
  }

 private:
  static hnswlib::tableint CastIndex(size_t index) {
    return narrow_cast<hnswlib::tableint>(index);
  }

  static NeighborsType MakeNeighbors(const hnswlib::linklistsizeint* list) {
    // Hnswlib stores list as a size in 2 bytes + list content with offset of 4 bytes.
    auto size = *pointer_cast<const uint16_t*>(list);
    auto start = pointer_cast<const std::byte*>(list + 1);
    return NeighborsType(VectorNoPtr(start), VectorNoPtr(start + size * sizeof(VectorNo)));
  }

  const HnswlibIndex<YbHnsw::DistanceType>& index_;
};

Status YbHnsw::Import(
    const HnswlibIndex<DistanceType>& index,
    const std::string& path,
    const vector_index::VectorPayloadMap* payloads,
    std::span<const vector_index::VectorLSMDeletion> deletions) {
  YbHnswHnswlibIndexAdapter inspector(index, payloads);
  YbHnswBuilder builder(inspector, *block_cache_, path, deletions, RaBitQKind(*metric_));
  std::tie(file_block_cache_, header_) = VERIFY_RESULT(builder.Build());
  return InitLayout();
}

Status YbHnsw::Init(const std::string& path) {
  std::unique_ptr<RandomAccessFile> file;
  RETURN_NOT_OK(block_cache_->env().NewRandomAccessFile(path, &file));
  file_block_cache_ = std::make_unique<FileBlockCache>(*block_cache_, std::move(file));
  header_ = VERIFY_RESULT(file_block_cache_->Load());
  return InitLayout();
}

Status YbHnsw::InitLayout() {
  rabitq_.reset();
  const auto num_blocks = file_block_cache_->size();
  const auto num_vectors = header_.layers.front().size;
  auto blocks_in_file = [num_blocks, num_vectors](size_t first, size_t per_block) {
    return first <= num_blocks && ceil_div(num_vectors, per_block) <= num_blocks - first;
  };
  if (header_.coordinates_amount_per_block) {
    SCHECK_EQ(header_.vector_data_size, sizeof(VectorData), Corruption,
              "Wrong size of vector data without coordinates");
    SCHECK(blocks_in_file(header_.coordinates_block, header_.coordinates_amount_per_block),
           Corruption, "Coordinate blocks out of the file");
  }
  if (!header_.rabitq) {
    return Status::OK();
  }
  const auto& rabitq_header = *header_.rabitq;
  auto kind = metric_->Kind();
  SCHECK(kind && static_cast<uint64_t>(std::to_underlying(*kind)) == rabitq_header.distance_kind,
         Corruption,
         Format("Vectors quantized for distance kind $0 searched with $1",
                rabitq_header.distance_kind, kind));
  SCHECK_GT(header_.coordinates_amount_per_block, 0U, Corruption,
            "Quantized vectors without coordinate blocks");
  SCHECK_GT(rabitq_header.code_amount_per_block, 0U, Corruption, "No codes per block");
  SCHECK(blocks_in_file(rabitq_header.code_block, rabitq_header.code_amount_per_block),
         Corruption, "Code blocks out of the file");
  SCHECK_EQ(rabitq_header.centroid.size(), header_.dimensions, Corruption,
            "Wrong centroid size");
  rabitq_.emplace(*kind, header_.dimensions, rabitq_header.seed, rabitq_header.centroid);
  return Status::OK();
}

Result<YbHnsw::SearchResult> YbHnsw::Search(
    const std::byte* query_vector, const vector_index::SearchOptions& options,
    YbHnswSearchContext& context) const {
  // A chunk with only deletions has neither vectors nor tenants.
  if (!header_.layers.front().size) {
    return SearchResult();
  }
  const bool has_tenants = header_.num_tenant_directory_blocks;
  SCHECK(has_tenants || options.tenant.empty(), InvalidArgument,
         "Tenant search of a vector index without tenants");
  SCHECK(!has_tenants || !options.tenant.empty(), InvalidArgument,
         "Search of a vector index with tenants without a tenant");
  SearchCacheScope scs(context.search_cache, *this);
  context.search_cache.Bind(header_, *file_block_cache_);
  auto se = ScopeExit([&context] { context.search_cache.Release(); });
  YbHnswQuery query {
    .vector = query_vector,
    .rabitq = rabitq_ ? &rabitq_->PrepareQuery(pointer_cast<const CoordinateType*>(query_vector),
                                               context.rabitq_query)
                      : nullptr,
  };
  SearchResult result;
  if (!has_tenants) {
    result = SearchFrom(query, header_.entry, options, context);
  } else if (auto entry = FindTenantEntry(options.tenant, context.search_cache)) {
    result = SearchFrom(query, *entry, options, context);
  }
  RETURN_NOT_OK(context.search_cache.status());
  return result;
}

std::optional<VectorNo> YbHnsw::FindTenantEntry(Slice tenant, SearchCache& cache) const {
  // Number of blocks after the first one that start with a tenant not greater than tenant.
  const auto& boundaries = header_.tenant_directory_boundaries;
  auto block = std::ranges::upper_bound(
      boundaries, tenant, {}, [](const std::string& boundary) { return Slice(boundary); }) -
      boundaries.begin();
  auto data = cache.Data(header_.tenant_directory_block + block);
  if (!data) {
    return std::nullopt;
  }
  return TenantDirectoryBlock(data).Find(tenant);
}

YbHnsw::SearchResult YbHnsw::SearchFrom(
    const YbHnswQuery& query, VectorNo entry, const vector_index::SearchOptions& options,
    YbHnswSearchContext& context) const {
  auto [best_vector, best_dist] = SearchInNonBaseLayers(query, entry, context.search_cache);
  SearchInBaseLayer(query, best_vector, best_dist, options, context);
  if (query.rabitq) {
    Rerank(query, options.max_num_results, context);
  }
  return MakeResult(options.max_num_results, context);
}

size_t YbHnsw::VectorLevel(VectorNo vector) const {
  // Upper layers are prefixes of vector numbers.
  auto level = header_.max_level;
  while (level > 0 && vector >= header_.layers[level].size) {
    --level;
  }
  return level;
}

YbHnsw::SearchResult YbHnsw::MakeResult(size_t max_results, YbHnswSearchContext& context) const {
  return vector_index::MakeResult<DistanceType>(
      max_results, context.top.data(),
      [&](const auto& entry) {
        auto [vector_id, payload] = context.search_cache.GetVectorIdAndPayload(entry.second);
        return vector_index::VectorWithDistance<DistanceType>(
            vector_id, entry.first, ValueBuffer(payload));
      });
}

void YbHnsw::Rerank(
    const YbHnswQuery& query, size_t max_results, YbHnswSearchContext& context) const {
  if (!max_results) {
    context.top.clear();
    return;
  }
  auto& cache = context.search_cache;
  auto& candidates = context.rerank_candidates;
  candidates.clear();
  const auto epsilon = static_cast<float>(FLAGS_yb_hnsw_rabitq_rerank_epsilon);
  for (auto [distance, vector] : context.top.data()) {
    // The search has read the code, so it is in a block the cache holds.
    auto* code = cache.CodePtr(vector);
    if (!code) {
      return;
    }
    candidates.emplace_back(distance - rabitq_->ErrorBound(*query.rabitq, code, epsilon), vector);
  }
  std::ranges::sort(candidates);
  auto& reranked = context.reranked;
  reranked.clear();
  for (auto [lower_bound, vector] : candidates) {
    if (reranked.size() == max_results && lower_bound >= reranked.top().first) {
      break;
    }
    auto* coordinates = cache.CoordinatesPtr(vector);
    if (!coordinates) {
      return;
    }
    auto distance = Distance(query.vector, coordinates);
    if (reranked.size() < max_results) {
      reranked.push({distance, vector});
    } else if (distance < reranked.top().first) {
      reranked.replace_top({distance, vector});
    }
  }
  context.top.swap(reranked);
}

std::pair<VectorNo, YbHnsw::DistanceType> YbHnsw::SearchInNonBaseLayers(
    const YbHnswQuery& query, VectorNo entry, SearchCache& cache) const {
  auto best_vector = entry;
  auto best_dist = Distance(query, best_vector, cache);
  VLOG_WITH_FUNC(4) << "best_vector: " << best_vector << ", best_dist: " << best_dist;

  for (auto level = VectorLevel(entry); level > 0;) {
    if (!cache.status().ok()) {
      break;
    }
    auto updated = false;
    VLOG_WITH_FUNC(4)
        << "level: " << level << ", best_vector: " << best_vector << ", best_dist: " << best_dist;
    for (auto neighbor : cache.GetNeighborsInNonBaseLayer(level, best_vector)) {
      auto neighbor_dist = Distance(query, neighbor, cache);
      VLOG_WITH_FUNC(4)
          << "level: " << level << ", neighbor: " << neighbor << ", neighbor_dist: "
          << neighbor_dist;
      if (neighbor_dist < best_dist) {
        best_vector = neighbor;
        best_dist = neighbor_dist;
        updated = true;
      }
    }
    if (!updated) {
      --level;
    }
  }
  return {best_vector, best_dist};
}

void YbHnsw::SearchInBaseLayer(
    const YbHnswQuery& query, VectorNo best_vector, DistanceType best_dist,
    const vector_index::SearchOptions& options, YbHnswSearchContext& context) const {
  auto& top = context.top;
  top.clear();
  auto& extra_top = context.extra_top;
  extra_top.clear();
  auto& visited = context.visited;
  visited.clear();
  auto& next = context.next;
  next.clear();
  auto& cache = context.search_cache;

  // We will visit at least entry vector and its neighbors.
  // So could use the following as initial capacity for visited.
  visited.reserve(header_.config.connectivity_base + 1u);

  const auto ef = query.rabitq
      ? static_cast<size_t>(options.ef * FLAGS_TEST_yb_hnsw_rabitq_ef_multiplier) : options.ef;
  const auto num_candidates = std::max<size_t>(ef, options.max_num_results);
  // Rerank picks the results from all candidates of quantized vectors.
  const auto top_limit = query.rabitq ? num_candidates : options.max_num_results;
  const auto extra_top_limit = num_candidates - top_limit;
  // The filter must not see the Nil id that GetVectorIdAndPayload returns after a failed load.
  auto accepted = [&options, &cache](VectorNo vector) {
    if (!options.filter) {
      return true;
    }
    auto [vector_id, payload] = cache.GetVectorIdAndPayload(vector);
    return cache.status().ok() && options.filter(vector_id, payload);
  };
  next.push({best_dist, best_vector});
  if (accepted(best_vector)) {
    top.push({best_dist, best_vector});
  }
  visited.set(best_vector);

  while (!next.empty()) {
    if (!cache.status().ok()) {
      return;
    }
    auto [dist, vector] = next.top();
    VLOG_WITH_FUNC(4) << "vector: " << vector << ", dist: " << dist << ", best_dist: " << best_dist;
    if (dist > best_dist && extra_top.size() == extra_top_limit && top.size() == top_limit) {
      break;
    }
    next.pop();
    auto neighbors = cache.GetNeighborsInBaseLayer(vector);
    visited.reserve(visited.size() + std::ranges::size(neighbors));

    for (auto neighbor : neighbors) {
      if (visited.set(neighbor)) {
        continue;
      }
      auto neighbor_dist = Distance(query, neighbor, cache);

      if (top.size() < top_limit || extra_top.size() < extra_top_limit ||
          neighbor_dist < best_dist) {
        next.push({neighbor_dist, neighbor});
        if (accepted(neighbor)) {
          if (top.size() == top_limit) {
            auto extra_push = top.top().first;
            if (neighbor_dist < extra_push) {
              top.replace_top({neighbor_dist, neighbor});
            } else {
              extra_push = neighbor_dist;
            }
            if (extra_top.size() < extra_top_limit) {
              extra_top.push(extra_push);
            } else if (extra_top_limit && extra_push < extra_top.top()) {
              extra_top.replace_top(extra_push);
            }
          } else {
            top.push({neighbor_dist, neighbor});
          }
          best_dist = extra_top.empty() ? top.top().first : extra_top.top();
        }
      }
    }
  }
}

YbHnsw::DistanceType YbHnsw::Distance(const std::byte* lhs, const std::byte* rhs) const {
  return metric_->Distance(lhs, rhs);
}

YbHnsw::DistanceType YbHnsw::Distance(
    const YbHnswQuery& query, size_t vector, SearchCache& cache) const {
  if (query.rabitq) {
    auto* code = cache.CodePtr(vector);
    return code ? rabitq_->Estimate(*query.rabitq, code) : std::numeric_limits<DistanceType>::max();
  }
  auto coordinates = cache.CoordinatesPtr(vector);
  if (!coordinates) {
    return std::numeric_limits<DistanceType>::max();
  }
  return Distance(query.vector, coordinates);
}

const Header& YbHnsw::header() const {
  return header_;
}

YbHnswDeletionsLookup::YbHnswDeletionsLookup(const YbHnsw& hnsw)
    : header_(hnsw.header_), file_block_cache_(hnsw.file_block_cache_.get()),
      filters_(header_.num_deletions ? size_t{1} << header_.deletion_filter_bits : 0) {}

YbHnswDeletionsLookup::~YbHnswDeletionsLookup() {
  for (size_t prefix = 0; prefix != filters_.size(); ++prefix) {
    if (filters_[prefix]) {
      file_block_cache_->Release(header_.deletion_filter_block + prefix);
    }
  }
  for (const auto& [index, data] : data_blocks_) {
    file_block_cache_->Release(index);
  }
}

Result<const std::byte*> YbHnswDeletionsLookup::TakeDataBlock(size_t index) {
  auto it = data_blocks_.find(index);
  if (it != data_blocks_.end()) {
    return it->second;
  }
  auto* data = VERIFY_RESULT(file_block_cache_->Take(index));
  data_blocks_.emplace(index, data);
  return data;
}

Result<HybridTime> YbHnswDeletionsLookup::Find(const vector_index::VectorId& vector_id) {
  if (!header_.num_deletions) {
    return HybridTime::kInvalid;
  }
  const auto key = vector_id.AsSlice();
  const auto filter_prefix = VectorIdPrefix(key, header_.deletion_filter_bits);
  auto& filter = filters_[filter_prefix];
  if (!filter) {
    filter = VERIFY_RESULT(file_block_cache_->Take(header_.deletion_filter_block + filter_prefix));
  }
  if (!rocksdb::FixedSizeFilterKeyMayMatch(Slice(filter, header_.deletion_filter_size), key)) {
    return HybridTime::kInvalid;
  }

  const auto block = header_.deletion_block + VectorIdPrefix(key, header_.deletion_bits);
  const auto block_size = file_block_cache_->BlockContentsSize(block);
  if (!block_size) {
    return HybridTime::kInvalid;
  }
  const auto suffix = key.WithoutPrefix(header_.deletion_bits / 8);
  const auto entry_size = DeletionEntrySize(header_.deletion_bits);
  RETURN_NOT_OK(CheckDeletionBlockSize(block, block_size, entry_size));
  auto* data = VERIFY_RESULT(TakeDataBlock(block));
  auto entries = std::views::iota(size_t{0}, block_size / entry_size);
  auto entry_suffix = [data, entry_size, &suffix](size_t entry) {
    return Slice(data + entry * entry_size, suffix.size());
  };
  auto it = std::ranges::lower_bound(entries, suffix, {}, entry_suffix);
  if (it == entries.end() || entry_suffix(*it) != suffix) {
    return HybridTime::kInvalid;
  }
  return HybridTime(Load<uint64_t, HnswEndian>(data + *it * entry_size + suffix.size()));
}

Status YbHnsw::ForEachDeletion(const vector_index::VectorLSMDeletionCallback& f) const {
  if (!header_.num_deletions) {
    return Status::OK();
  }
  const auto skipped_bytes = header_.deletion_bits / 8;
  const auto suffix_size = sizeof(vector_index::VectorId) - skipped_bytes;
  const auto entry_size = DeletionEntrySize(header_.deletion_bits);
  std::array<std::byte, sizeof(vector_index::VectorId)> vector_id;
  for (size_t prefix = 0; prefix != size_t{1} << header_.deletion_bits; ++prefix) {
    const auto block = header_.deletion_block + prefix;
    const auto block_size = file_block_cache_->BlockContentsSize(block);
    if (!block_size) {
      continue;
    }
    if (skipped_bytes) {
      // The skipped bytes are the leading bytes of the prefix.
      std::array<std::byte, sizeof(uint32_t)> prefix_bytes;
      BigEndian::Store32(prefix_bytes.data(), narrow_cast<uint32_t>(
          prefix << (32 - header_.deletion_bits)));
      memcpy(vector_id.data(), prefix_bytes.data(), skipped_bytes);
    }
    RETURN_NOT_OK(CheckDeletionBlockSize(block, block_size, entry_size));
    auto* data = VERIFY_RESULT(file_block_cache_->Take(block));
    auto release = ScopeExit([this, block] { file_block_cache_->Release(block); });
    for (auto* entry = data, *end = data + block_size; entry != end;
         entry += entry_size) {
      memcpy(vector_id.data() + skipped_bytes, entry, suffix_size);
      RETURN_NOT_OK(f(vector_index::VectorLSMDeletion {
        .vector_id = vector_index::TryFullyDecodeVectorId(
            Slice(vector_id.data(), vector_id.size())),
        .hybrid_time = HybridTime(Load<uint64_t, HnswEndian>(entry + suffix_size)),
      }));
    }
  }
  return Status::OK();
}

const std::byte* SearchCache::Data(size_t index) {
  auto& block = blocks_[index];
  if (block) {
    return block;
  }
  // The result of a failed search is discarded, so no point in loading more blocks.
  if (!status_.ok()) {
    return nullptr;
  }
  auto data = file_block_cache_->Take(index);
  if (!data.ok()) {
    status_ = data.status();
    return nullptr;
  }
  used_blocks_.push_back(index);
  return block = *data;
}

void SearchCache::Bind(std::reference_wrapper<const Header> header, FileBlockCache& cache) {
  DCHECK(used_blocks_.empty());
  header_ = &header.get();
  file_block_cache_ = &cache;
  blocks_.resize(cache.size());
}

void SearchCache::Release() {
  for (auto block : used_blocks_) {
    blocks_[block] = nullptr;
    file_block_cache_->Release(block);
  }
  used_blocks_.clear();
  status_ = Status::OK();
}

boost::iterator_range<MisalignedPtr<const VectorNo>> SearchCache::GetNeighborsInBaseLayer(
    size_t vector) {
  auto vector_data = VectorHeader(vector);
  if (!vector_data.raw()) {
    return {};
  }
  auto base_ptr = Data(*YB_MISALIGNED_PTR(vector_data, VectorData, base_layer_neighbors_block));
  if (!base_ptr) {
    return {};
  }
  auto begin = *YB_MISALIGNED_PTR(vector_data, VectorData, base_layer_neighbors_begin);
  auto end = *YB_MISALIGNED_PTR(vector_data, VectorData, base_layer_neighbors_end);
  return boost::make_iterator_range(
      MisalignedPtr<const VectorNo>(base_ptr + begin * kNeighborSize),
      MisalignedPtr<const VectorNo>(base_ptr + end * kNeighborSize));
}

MisalignedPtr<const VectorData> SearchCache::VectorHeader(size_t vector) {
  return MisalignedPtr<const VectorData>(BlockPtr(
      header_->vector_data_block, header_->vector_data_amount_per_block, vector,
      header_->vector_data_size));
}

boost::iterator_range<MisalignedPtr<const VectorNo>> SearchCache::GetNeighborsInNonBaseLayer(
    size_t level, size_t vector) {
  auto max_vectors_per_block = header_->max_vectors_per_non_base_block;
  auto block_index = vector / max_vectors_per_block;
  vector %= max_vectors_per_block;
  auto& layer = header_->layers[level];
  auto base_ptr = Data(layer.block + block_index);
  if (!base_ptr) {
    return {};
  }
  auto finish = Load<NeighborsRefType, HnswEndian>(base_ptr + vector * kNeighborsRefSize);
  auto start = vector > 0
      ? Load<NeighborsRefType, HnswEndian>(base_ptr + (vector - 1) * kNeighborsRefSize) : 0;
  size_t refs_count;
  if (block_index == layer.last_block_index) {
    refs_count = layer.last_block_vectors_amount;
  } else {
    refs_count = max_vectors_per_block;
  }
  base_ptr += refs_count * kNeighborsRefSize;

  auto result = boost::make_iterator_range(
      MisalignedPtr<const VectorNo>(base_ptr + start * kNeighborSize),
      MisalignedPtr<const VectorNo>(base_ptr + finish * kNeighborSize));
  VLOG_WITH_FUNC(4) << AsString(result);
  return result;
}

const std::byte* SearchCache::BlockPtr(
    size_t block, size_t entries_per_block, size_t entry, size_t entry_size) {
  block += entry / entries_per_block;
  entry %= entries_per_block;
  auto data = Data(block);
  return data ? data + entry * entry_size : nullptr;
}

Slice SearchCache::GetVectorDataSlice(size_t vector) {
  auto vector_data = VectorHeader(vector);
  if (!vector_data.raw()) {
    return Slice();
  }
  auto base_ptr = Data(
      *YB_MISALIGNED_PTR(vector_data, VectorData, aux_data_block));
  if (!base_ptr) {
    return Slice();
  }
  auto begin = *YB_MISALIGNED_PTR(vector_data, VectorData, aux_data_begin);
  auto end = *YB_MISALIGNED_PTR(vector_data, VectorData, aux_data_end);
  return Slice(base_ptr + begin, base_ptr + end);
}

std::pair<vector_index::VectorId, Slice> SearchCache::GetVectorIdAndPayload(size_t vector) {
  auto data = GetVectorDataSlice(vector);
  // Empty only when a block failed to load, see SearchCache::status().
  if (data.empty()) {
    return {vector_index::VectorId::Nil(), Slice()};
  }
  return {
      vector_index::TryFullyDecodeVectorId(data.Prefix(sizeof(vector_index::VectorId))),
      data.WithoutPrefix(sizeof(vector_index::VectorId))};
}

const std::byte* SearchCache::CoordinatesPtr(size_t vector) {
  if (!header_->coordinates_amount_per_block) {
    auto header = VectorHeader(vector).raw();
    return header ? header + offsetof(VectorData, coordinates) : nullptr;
  }
  return BlockPtr(
      header_->coordinates_block, header_->coordinates_amount_per_block, vector,
      header_->dimensions * sizeof(YbHnsw::CoordinateType));
}

const std::byte* SearchCache::CodePtr(size_t vector) {
  DCHECK(header_->rabitq);
  return BlockPtr(
      header_->rabitq->code_block, header_->rabitq->code_amount_per_block, vector,
      RaBitQ::CodeSize(header_->dimensions));
}

HnswDistanceType UsearchMetric::Distance(
    const std::byte* lhs, const std::byte* rhs) {
  return vector_index::MetricDistance(impl_, lhs, rhs);
}

std::optional<vector_index::DistanceKind> UsearchMetric::Kind() const {
  using unum::usearch::metric_kind_t;
  if (impl_.scalar_kind() != unum::usearch::scalar_kind_t::f32_k) {
    return std::nullopt;
  }
  switch (impl_.metric_kind()) {
    case metric_kind_t::l2sq_k:
      return vector_index::DistanceKind::kL2Squared;
    case metric_kind_t::ip_k:
      return vector_index::DistanceKind::kInnerProduct;
    case metric_kind_t::cos_k:
      return vector_index::DistanceKind::kCosine;
    default:
      return std::nullopt;
  }
}


}  // namespace yb::hnsw
