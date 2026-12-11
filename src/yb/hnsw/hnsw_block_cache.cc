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

#include "yb/hnsw/hnsw_block_cache.h"

#include <bit>

#include <boost/intrusive/list.hpp>

#include "yb/hnsw/block_writer.h"
#include "yb/rocksdb/cache.h"

#include "yb/util/crc.h"
#include "yb/util/flags.h"
#include "yb/util/metrics.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/unique_lock.h"

using namespace yb::size_literals;

DEFINE_RUNTIME_AUTO_bool(yb_hnsw_write_block_checksums, kLocalPersisted, false, true,
    "End every block of new YbHnsw vector index chunks with a checksum, footer flag 0x02. Older "
    "releases ignore the checksums.");

DEFINE_test_flag(bool, yb_hnsw_ignore_block_trailers, false,
    "Read YbHnsw files like older releases, which ignore block trailers.");

METRIC_DEFINE_counter(server, vector_index_cache_hit, "Vector index block cache hits",
                      yb::MetricUnit::kCacheHits,
                      "Number of hits of vector index block cache");

METRIC_DEFINE_counter(server, vector_index_cache_query, "Vector index block cache query",
                      yb::MetricUnit::kCacheQueries,
                      "Number of queries of vector index block cache");

METRIC_DEFINE_counter(server, vector_index_read, "Vector index block read bytes",
                      yb::MetricUnit::kBytes,
                      "Number of bytes read by vector index block cache");

METRIC_DEFINE_counter(server, vector_index_cache_add, "Vector index block bytes added to cache",
                      yb::MetricUnit::kBytes,
                      "Number of bytes added to vector index block cache");

METRIC_DEFINE_counter(server, vector_index_cache_evict,
                      "Vector index block bytes evicted from cache",
                      yb::MetricUnit::kBytes,
                      "Number of bytes evicted from vector index block cache");

METRIC_DEFINE_counter(server, vector_index_cache_remove,
                      "Vector index block bytes removed from cache",
                      yb::MetricUnit::kBytes,
                      "Number of bytes removed from vector index block cache");

METRIC_DEFINE_event_stats(server, vector_index_cache_read_us,
                          "Time to read vector index chunk", yb::MetricUnit::kMicroseconds,
                          "Time (microseconds) that was spent reading index chunk.");

METRIC_DEFINE_event_stats(server, vector_index_cache_take_wait_us,
                          "Time to take wait vector index chunk", yb::MetricUnit::kMicroseconds,
                          "Time (microseconds) that was spent waiting while taking index chunk.");

namespace yb::hnsw {

namespace {

template <class Type, class Value, class Writer>
concept HasAppend = requires(Writer& writer) {
  writer.template Append<Type>(std::declval<Value>());
};

template <class Type, class Reader>
concept HasRead = requires(Reader& reader) {
  reader.template Read<Type>();
};

template <class Type, class Value, class Writer>
requires(HasAppend<Type, Value, Writer>)
void ConvertField(const Value& value, Writer& writer) {
  writer.template Append<Type>(value);
}

template <class Converter, class Type>
using RefForConverter = std::conditional_t<HasRead<uint64_t, Converter>, Type, const Type>&;

template <class Writer>
requires(HasAppend<uint64_t, uint64_t, Writer>)
void Convert(size_t flags, const std::string& value, Writer& writer) {
  writer.template Append<uint64_t>(value.size());
  writer.AppendBytes(value);
}

template <class Reader>
requires(HasRead<uint64_t, Reader>)
void Convert(size_t flags, std::string& value, Reader& reader) {
  value = reader.ReadBytes(reader.template Read<uint64_t>()).ToBuffer();
}

// Floats are stored as their bits, since writers convert the byte order of integers only.
template <class Writer>
requires(HasAppend<uint32_t, uint32_t, Writer>)
void Convert(size_t flags, float value, Writer& writer) {
  writer.template Append<uint32_t>(std::bit_cast<uint32_t>(value));
}

template <class Reader>
requires(HasRead<uint32_t, Reader>)
void Convert(size_t flags, float& value, Reader& reader) {
  value = std::bit_cast<float>(reader.template Read<uint32_t>());
}

template <class Converter>
void Convert(size_t flags, RefForConverter<Converter, LayerInfo> entry, Converter& serializer) {
  ConvertField<uint64_t>(entry.size, serializer);
  ConvertField<uint64_t>(entry.block, serializer);
  ConvertField<uint64_t>(entry.last_block_index, serializer);
  ConvertField<uint64_t>(entry.last_block_vectors_amount, serializer);
}

template <class Vector, class Writer>
requires(HasAppend<uint64_t, uint64_t, Writer>)
void ConvertVector(size_t flags, const Vector& vector, Writer& writer) {
  writer.template Append<uint64_t>(vector.size());
  for (const auto& entry : vector) {
    Convert(flags, entry, writer);
  }
}

template <class Type, class Value, class Reader>
requires(HasRead<Type, Reader>)
void ConvertField(Value& value, Reader& reader) {
  value = reader.template Read<Type>();
}

template <class Vector, class Reader>
requires(HasRead<uint64_t, Reader>)
void ConvertVector(size_t flags, Vector& vector, Reader& reader) {
  auto size = reader.template Read<uint64_t>();
  vector.resize(size);
  for (size_t i = 0; i < size; ++i) {
    Convert(flags, vector[i], reader);
  }
}

template <class Converter>
void Convert(size_t flags, RefForConverter<Converter, Config> config, Converter& serializer) {
  ConvertField<uint64_t>(config.connectivity, serializer);
  ConvertField<uint64_t>(config.connectivity_base, serializer);
}

// The first byte of the footer is a set of flags for the fields it holds:
//   0x01, always set: the fields of every release.
//   0x02: every block ends with a CRC32C trailer, see kBlockTrailerSize.
//   0x04: the tenant directory, see Header::tenant_directory_block.
//   0x08: vector deletions, see Header::deletion_block.
//   0x10: RaBitQ quantized vectors, see Header::rabitq.
//   0x20: coordinates in their own blocks, see Header::coordinates_block.
// A chunk without trailers, tenants, deletions and coordinate blocks holds 0x01 alone, which older
// releases read as their version 1. They also read 0x03 like version 1: they find data inside a
// block by offsets from other blocks and never read past them, so they ignore the trailers. Once
// yb_hnsw_separate_coordinates is promoted, new chunks have 0x20 and older releases reject them.
constexpr uint8_t kFooterBase = 0x01;
constexpr uint8_t kFooterBlockTrailers = 0x02;
constexpr uint8_t kFooterTenantDirectory = 0x04;
constexpr uint8_t kFooterDeletions = 0x08;
constexpr uint8_t kFooterRaBitQ = 0x10;
constexpr uint8_t kFooterCoordinateBlocks = 0x20;
constexpr uint8_t kFooterKnownFlags =
    kFooterBase | kFooterBlockTrailers | kFooterTenantDirectory | kFooterDeletions |
    kFooterRaBitQ | kFooterCoordinateBlocks;

uint8_t FooterFlags(const Header& header, HasBlockTrailers has_block_trailers) {
  return kFooterBase | (has_block_trailers ? kFooterBlockTrailers : 0) |
         (header.num_tenant_directory_blocks ? kFooterTenantDirectory : 0) |
         (header.num_deletions ? kFooterDeletions : 0) |
         (header.rabitq ? kFooterRaBitQ : 0) |
         (header.coordinates_amount_per_block ? kFooterCoordinateBlocks : 0);
}

template <class Converter>
void Convert(
    size_t flags, RefForConverter<Converter, RaBitQHeader> rabitq, Converter& serializer) {
  ConvertField<uint64_t>(rabitq.distance_kind, serializer);
  ConvertField<uint64_t>(rabitq.seed, serializer);
  ConvertVector(flags, rabitq.centroid, serializer);
  ConvertField<uint64_t>(rabitq.code_block, serializer);
  ConvertField<uint64_t>(rabitq.code_amount_per_block, serializer);
}

template <class Converter>
void Convert(size_t flags, RefForConverter<Converter, Header> header, Converter& serializer) {
  ConvertField<uint64_t>(header.dimensions, serializer);
  ConvertField<uint64_t>(header.vector_data_size, serializer);
  ConvertField<VectorNo>(header.entry, serializer);
  ConvertField<uint64_t>(header.max_level, serializer);
  Convert(flags, header.config, serializer);
  ConvertField<uint64_t>(header.max_block_size, serializer);
  ConvertField<uint64_t>(header.max_vectors_per_non_base_block, serializer);
  ConvertField<uint64_t>(header.vector_data_block, serializer);
  ConvertField<uint64_t>(header.vector_data_amount_per_block, serializer);
  ConvertVector(flags, header.layers, serializer);
  if (flags & kFooterTenantDirectory) {
    ConvertField<uint64_t>(header.tenant_directory_block, serializer);
    ConvertField<uint64_t>(header.num_tenant_directory_blocks, serializer);
    ConvertVector(flags, header.tenant_directory_boundaries, serializer);
  }
  if (flags & kFooterDeletions) {
    ConvertField<uint64_t>(header.num_deletions, serializer);
    ConvertField<uint64_t>(header.deletion_bits, serializer);
    ConvertField<uint64_t>(header.deletion_block, serializer);
    ConvertField<uint64_t>(header.deletion_filter_bits, serializer);
    ConvertField<uint64_t>(header.deletion_filter_block, serializer);
    ConvertField<uint64_t>(header.deletion_filter_size, serializer);
  }
  if (flags & kFooterCoordinateBlocks) {
    ConvertField<uint64_t>(header.coordinates_block, serializer);
    ConvertField<uint64_t>(header.coordinates_amount_per_block, serializer);
  }
  if (flags & kFooterRaBitQ) {
    if constexpr (HasRead<uint64_t, Converter>) {
      Convert(flags, header.rabitq.emplace(), serializer);
    } else {
      // SerializedSize also counts the fields of a header without them.
      Convert(flags, header.rabitq ? *header.rabitq : RaBitQHeader(), serializer);
    }
  }
}

class WriteCounter {
 public:
  size_t value() const {
    return value_;
  }

  template <class Value>
  void Append(Value value) {
    value_ += sizeof(Value);
  }

  void AppendBytes(const std::string& value) {
    value_ += value.size();
  }

 private:
  size_t value_ = 0;
};

size_t SerializedSize(const Header& header, size_t flags) {
  WriteCounter counter;
  Convert(flags, header, counter);
  return counter.value();
}

class SliceReader {
 public:
  explicit SliceReader(Slice input) : input_(input) {}

  size_t Left() const {
    return input_.size();
  }

  template <class Value>
  Value Read() {
    Value result;
    memcpy(&result, input_.data(), sizeof(result));
    input_.RemovePrefix(sizeof(Value));
    return result;
  }

  Slice ReadBytes(size_t size) {
    auto result = input_.Prefix(size);
    input_.RemovePrefix(size);
    return result;
  }
 private:
  Slice input_;
};

template <class Out, class... Args>
void Deserialize(size_t flags, Out& out, Args&&... args) {
  Convert(flags, out, std::forward<Args&&>(args)...);
}

Status VerifyBlockTrailer(const RandomAccessFile& file, size_t offset, Slice block) {
  SCHECK_GE(
      block.size(), kBlockTrailerSize, Corruption,
      Format("Block at $0 in $1 is too small: $2", offset, file.filename(), block.size()));
  auto contents_size = block.size() - kBlockTrailerSize;
  auto expected = Load<uint32_t, HnswEndian>(block.data() + contents_size);
  auto actual = crc::Crc32c(block.data(), contents_size);
  if (actual != expected) {
    return STATUS_FORMAT(
        Corruption, "Block checksum mismatch at $0 in $1, size: $2, expected: $3, actual: $4",
        offset, file.filename(), block.size(), expected, actual);
  }
  return Status::OK();
}

} // namespace

void WriteBlockTrailer(DataBlock& block) {
  DCHECK_GE(block.size, kBlockTrailerSize);
  auto contents_size = block.size - kBlockTrailerSize;
  Store<uint32_t, HnswEndian>(
      block.data.get() + contents_size, crc::Crc32c(block.data.get(), contents_size));
}

BlockCacheMetrics::BlockCacheMetrics(const MetricEntityPtr& entity)
    : hit(METRIC_vector_index_cache_hit.Instantiate(entity)),
      query(METRIC_vector_index_cache_query.Instantiate(entity)),
      read(METRIC_vector_index_read.Instantiate(entity)),
      add(METRIC_vector_index_cache_add.Instantiate(entity)),
      evict(METRIC_vector_index_cache_evict.Instantiate(entity)),
      remove(METRIC_vector_index_cache_remove.Instantiate(entity)),
      read_us(METRIC_vector_index_cache_read_us.Instantiate(entity)),
      take_wait_us(METRIC_vector_index_cache_read_us.Instantiate(entity)) {
}

YB_STRONGLY_TYPED_BOOL(FailedTake);

struct CachedBlock {
  BlockCache* cache = nullptr;
  Uuid block_id;
  size_t size;
  size_t end;
  ScopedTrackedConsumption scoped_consumption;

  std::mutex mutex;
  size_t use_count GUARDED_BY(mutex) = 0;
  BlockCacheHandle handle GUARDED_BY(mutex);
  DataBlock content GUARDED_BY(mutex);
  std::shared_future<Result<const std::byte*>> load_future GUARDED_BY(mutex);

  void Init(BlockCache& cache_, size_t block_size, size_t block_end) {
    cache = &cache_;
    block_id = Uuid::Generate();
    size = block_size;
    end = block_end;
    scoped_consumption = ScopedTrackedConsumption(cache->mem_tracker(), sizeof(*this));
  }

  void Init(BlockCache& cache_, DataBlock&& context_data, size_t block_end) {
    Init(cache_, context_data.size, block_end);
    // An empty deletion block without a trailer is never taken, and the cache rejects an entry that
    // takes no space.
    if (!size) {
      return;
    }

    bool has_data;
    {
      std::lock_guard lock(mutex);
      content = std::move(context_data);
      has_data = content.data != nullptr;
    }
    if (has_data) {
      cache->Insert(*this, false);
    }
  }

  // The caller should call Release only if this succeeds.
  Result<const std::byte*> Take(RandomAccessFile& file, HasBlockTrailers has_trailer) {
    DCHECK_GT(size, 0);
    cache->metrics().query->Increment();

    UniqueLock lock(mutex);
    ++use_count;
    if (content.data) {
      cache->metrics().hit->Increment();
      auto result = content.data.get();
      auto need_handle = !handle && use_count == 1;
      lock.unlock();
      if (need_handle) {
        auto new_handle = cache->Lookup(*this);
        if (new_handle) {
          lock.lock();
          DCHECK(!handle);
          handle = new_handle;
        }
      }
      return result;
    }
    if (!load_future.valid()) {
      std::promise<Result<const std::byte*>> promise;
      load_future = promise.get_future();
      lock.unlock();
      auto result = Load(file, has_trailer);
      if (!result.ok()) {
        // Before the error is published, so a Take that starts after it reads the block again
        // instead of returning this error. Waiters hold their own copy of the future.
        lock.lock();
        load_future = {};
        --use_count;
        lock.unlock();
      }
      promise.set_value(result);
      return result;
    }

    auto future = load_future;
    lock.unlock();

    TEST_SYNC_POINT("CachedBlock::Take:WaitForLoad");
    auto start = MonoTime::Now();
    auto result = future.get();
    cache->metrics().take_wait_us->Increment((MonoTime::Now() - start).ToMicroseconds());
    if (!result.ok()) {
      // Another Take could have loaded the block since, so the handle could be ours to release.
      DoRelease(FailedTake::kTrue);
    }
    return result;
  }

  void Release() {
    DoRelease(FailedTake::kFalse);
  }

  void Unload() {
    {
      std::lock_guard lock(mutex);
      handle = {};
      if (use_count != 0) {
        return;
      }
      content.data.reset();
      load_future = {};
    }
    cache->metrics().evict->IncrementBy(size);
  }

  static void Delete(const Slice& key, void* value) {
    static_cast<CachedBlock*>(value)->Unload();
  }

 private:
  // A failed Take did not hold the block, so it does not count an eviction.
  void DoRelease(FailedTake failed_take) {
    BlockCacheHandle release_handle;
    {
      std::lock_guard lock(mutex);
      if (--use_count != 0) {
        return;
      }
      release_handle = std::exchange(handle, {});
    }
    if (release_handle) {
      cache->metrics().add->IncrementBy(size);
      cache->Release(release_handle);
    } else if (!failed_take) {
      cache->metrics().evict->IncrementBy(size);
    }
  }

  Result<const std::byte*> Load(RandomAccessFile& file, HasBlockTrailers has_trailer) {
    TEST_SYNC_POINT("CachedBlock::Load");
    auto start = MonoTime::Now();
    std::unique_ptr<std::byte[]> new_content(new std::byte[size]);
    Slice read_result;
    RETURN_NOT_OK(file.Read(end - size, size, &read_result, new_content.get()));
    RSTATUS_DCHECK_EQ(
        read_result.size(), size, Corruption,
        Format("Wrong number of read bytes in block $0 - $1", end - size, size));
    if (has_trailer) {
      RETURN_NOT_OK(VerifyBlockTrailer(file, end - size, read_result));
    }

    cache->metrics().read_us->Increment((MonoTime::Now() - start).ToMicroseconds());
    cache->metrics().read->IncrementBy(size);
    auto new_handle = cache->Insert(*this, true);
    cache->metrics().remove->IncrementBy(size);

    std::lock_guard lock(mutex);
    DCHECK_GT(use_count, 0);
    handle = new_handle;
    content.size = size;
    content.data = std::move(new_content);
    return content.data.get();
  }
};

FileBlockCacheBuilder::FileBlockCacheBuilder()
    : has_block_trailers_(FLAGS_yb_hnsw_write_block_checksums) {
}

DataBlock FileBlockCacheBuilder::MakeFooter(const Header& header) const {
  const auto flags = FooterFlags(header, has_block_trailers_);
  DataBlock buffer(
    sizeof(uint8_t) +
    SerializedSize(header, flags) + sizeof(uint64_t) * blocks_.size() +
    sizeof(uint32_t) + // CRC32
    sizeof(uint64_t)); // Size
  BlockWriter writer(buffer);
  writer.Append<uint8_t>(flags);
  Convert(flags, header, writer);
  uint64_t sum = 0;
  for (const auto& block : blocks_) {
    sum += block.size;
    writer.Append(sum);
  }
  writer.Append(crc::Crc32c(buffer.data.get(), buffer.size - writer.SpaceLeft()));
  writer.Append<uint64_t>(buffer.size);
  DCHECK_EQ(writer.SpaceLeft(), 0);
  return buffer;
}

FileBlockCache::FileBlockCache(
    BlockCache& block_cache, std::unique_ptr<RandomAccessFile> file,
    FileBlockCacheBuilder* builder)
    : block_cache_(block_cache), file_(std::move(file)) {
  if (!builder) {
    return;
  }
  has_block_trailers_ = HasBlockTrailers(
      builder->has_block_trailers() && !FLAGS_TEST_yb_hnsw_ignore_block_trailers);
  block_trailer_size_ = builder->has_block_trailers() ? kBlockTrailerSize : 0;
  auto& blocks = builder->blocks();
  size_t total_size = 0;
  size_t index = 0;
  AllocateBlocks(blocks.size());
  for (auto& data : blocks) {
    total_size += data.size;
    blocks_[index].Init(block_cache_, std::move(data), total_size);
    ++index;
  }
  blocks.clear();
}

FileBlockCache::~FileBlockCache() {
  for (size_t i = 0; i != size_; ++i) {
    block_cache_.Erase(blocks_[i]);
  }
}

void FileBlockCache::AllocateBlocks(size_t size) {
  size_ = size;
  blocks_.reset(new CachedBlock[size]);
}

Result<Header> FileBlockCache::Load() {
  DCHECK_EQ(blocks_, nullptr);

  using FooterSizeType = uint64_t;
  auto file_size = VERIFY_RESULT(file_->Size());
  SCHECK_GE(file_size, sizeof(FooterSizeType), Corruption, "Wrong file size");
  std::vector<std::byte> buffer(std::min<size_t>(1_KB, file_size));
  Slice footer_data;
  RETURN_NOT_OK(file_->Read(file_size - buffer.size(), buffer.size(), &footer_data, buffer.data()));
  SCHECK_GE(footer_data.size(), sizeof(FooterSizeType), Corruption, "Wrong number of read bytes");
  auto footer_size = LittleEndian::Load64(footer_data.end() - sizeof(FooterSizeType));
  SCHECK_GE(file_size, footer_size, Corruption, "Footer size greater than file size");
  // SliceReader does not check bounds, so require the flags and the header without layers.
  SCHECK_GE(
      footer_size,
      sizeof(uint8_t) + SerializedSize(Header(), kFooterBase) + sizeof(uint32_t) +
          sizeof(FooterSizeType),
      Corruption, "Footer size too small");
  if (footer_size > buffer.size()) {
    buffer.resize(footer_size);
    RETURN_NOT_OK(file_->Read(
        file_size - buffer.size(), buffer.size(), &footer_data, buffer.data()));
    SCHECK_EQ(footer_data.size(), footer_size, Corruption, "Wrong number of read footer bytes");
  }
  footer_data = footer_data.Suffix(footer_size)
                           .WithoutSuffix(sizeof(FooterSizeType) + sizeof(uint32_t));
  auto expected_crc = crc::Crc32c(footer_data.data(), footer_data.size());
  auto found_crc = LittleEndian::Load32(footer_data.end());
  SCHECK_EQ(expected_crc, found_crc, Corruption, "Wrong footer CRC");
  Header header;
  SliceReader reader(footer_data);
  size_t flags = reader.Read<uint8_t>();
  SCHECK(
      (flags & kFooterBase) && !(flags & ~kFooterKnownFlags), Corruption,
      Format("Unsupported vector index file flags: $0", flags));
  // The size check above covers only the fields of every release.
  SCHECK_GE(
      reader.Left(), SerializedSize(Header(), flags), Corruption, "Footer size too small");
  has_block_trailers_ = HasBlockTrailers(
      (flags & kFooterBlockTrailers) && !FLAGS_TEST_yb_hnsw_ignore_block_trailers);
  block_trailer_size_ = (flags & kFooterBlockTrailers) ? kBlockTrailerSize : 0;
  Deserialize(flags, header, reader);
  AllocateBlocks(reader.Left() / sizeof(uint64_t));
  size_t prev_end = 0;
  for (size_t i = 0; i < size_; i++) {
    auto new_end = reader.Read<uint64_t>();
    blocks_[i].Init(block_cache_, new_end - prev_end, new_end);
    prev_end = new_end;
  }
  return header;
}

Result<const std::byte*> FileBlockCache::Take(size_t index) {
  return blocks_[index].Take(*file_, has_block_trailers_);
}

void FileBlockCache::Release(size_t index) {
  blocks_[index].Release();
}

size_t FileBlockCache::BlockContentsSize(size_t index) const {
  return blocks_[index].size - block_trailer_size_;
}

BlockCache::BlockCache(
    Env& env, const MemTrackerPtr& mem_tracker, const MetricEntityPtr& metric_entity,
    rocksdb::Cache& block_cache)
    : env_(env),
      mem_tracker_(MemTracker::FindOrCreateTracker("vector_index_block_cache", mem_tracker)),
      metadata_mem_tracker_(MemTracker::FindOrCreateTracker("metadata", mem_tracker_)),
      metrics_(std::make_unique<BlockCacheMetrics>(metric_entity)),
      block_cache_(block_cache) {
}

BlockCache::~BlockCache() = default;

size_t BlockCache::capacity() const {
  return block_cache_.GetCapacity();
}

BlockCacheHandle BlockCache::Insert(CachedBlock& block, bool retain) {
  rocksdb::Cache::Handle* result;
  auto status = block_cache_.Insert(
      block.block_id.AsSlice(), rocksdb::kInMultiTouchId, &block, block.size, &CachedBlock::Delete,
      retain ? &result : nullptr);
  if (!status.ok()) {
    LOG_WITH_FUNC(WARNING) << "Failure: " << status;
    return BlockCacheHandle{};
  }
  return BlockCacheHandle(result);
}

void BlockCache::Release(BlockCacheHandle handle) {
  block_cache_.Release(static_cast<rocksdb::Cache::Handle*>(handle.handle_));
}

BlockCacheHandle BlockCache::Lookup(CachedBlock& block) {
  return BlockCacheHandle(block_cache_.Lookup(block.block_id.AsSlice(), rocksdb::kInMultiTouchId));
}

void BlockCache::Erase(CachedBlock& block) {
  block_cache_.Erase(block.block_id.AsSlice());
}

} // namespace yb::hnsw
