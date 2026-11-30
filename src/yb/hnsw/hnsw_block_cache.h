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

#include "yb/hnsw/types.h"

#include "yb/rocksdb/rocksdb_fwd.h"

#include "yb/util/env.h"
#include "yb/util/metrics_fwd.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::hnsw {

// Each block ends with the CRC32C of the rest of the block.
constexpr size_t kBlockTrailerSize = sizeof(uint32_t);

YB_STRONGLY_TYPED_BOOL(HasBlockTrailers);

// Fills the trailer of a block whose contents are fully written.
void WriteBlockTrailer(DataBlock& block);

class FileBlockCacheBuilder {
 public:
  FileBlockCacheBuilder();

  // Whether the blocks of the file being built end with trailers, decided once per file.
  HasBlockTrailers has_block_trailers() const {
    return has_block_trailers_;
  }

  // A block is empty only when it has no data and no trailer, see Header::deletion_block.
  void Add(DataBlock&& block) {
    blocks_.push_back(std::move(block));
  }

  DataBlock MakeFooter(const Header& header) const;

  std::vector<DataBlock>& blocks() {
    return blocks_;
  }

 private:
  const HasBlockTrailers has_block_trailers_;
  std::vector<DataBlock> blocks_;
};

struct CachedBlock;

struct BlockCacheMetrics {
  explicit BlockCacheMetrics(const MetricEntityPtr& entity);

  CounterPtr hit;
  CounterPtr query;
  CounterPtr read;
  CounterPtr add;
  CounterPtr evict;
  CounterPtr remove;
  EventStatsPtr read_us;
  EventStatsPtr take_wait_us;
};

class FileBlockCache {
 public:
  FileBlockCache(
      BlockCache& block_cache, std::unique_ptr<RandomAccessFile> file,
      FileBlockCacheBuilder* builder = nullptr);
  ~FileBlockCache();

  Result<Header> Load();

  size_t size() const {
    return size_;
  }

  Result<const std::byte*> Take(size_t index);
  void Release(size_t index);

  // Returns the size of the block data, without its trailer.
  size_t BlockContentsSize(size_t index) const;

 private:
  void AllocateBlocks(size_t size);

  BlockCache& block_cache_;
  std::unique_ptr<RandomAccessFile> file_;
  std::unique_ptr<CachedBlock[]> blocks_;
  size_t size_ = 0;
  // False for files without footer flag 0x02, which have no block trailers.
  HasBlockTrailers has_block_trailers_ = HasBlockTrailers::kTrue;
  // The size of the block trailers the file has, also while they are ignored.
  size_t block_trailer_size_ = kBlockTrailerSize;
};

class BlockCacheHandle {
 public:
  BlockCacheHandle() = default;

  bool operator!() const {
    return handle_ == nullptr;
  }

  explicit operator bool() const {
    return handle_ != nullptr;
  }

 private:
  explicit BlockCacheHandle(void* handle) : handle_(handle) {}

  friend class BlockCache;
  void* handle_ = nullptr;
};

class BlockCache {
 public:
  BlockCache(
      Env& env, const MemTrackerPtr& mem_tracker, const MetricEntityPtr& metric_entity,
      rocksdb::Cache& block_cache);
  ~BlockCache();

  // The underlying RocksDB block cache. Exposed so callers can reserve space in it (see
  // vector_index::BlockCacheReservation / IndexWrapperBase::ReserveBlockCacheSpace).
  rocksdb::Cache& cache() const {
    return block_cache_;
  }

  Env& env() const {
    return env_;
  }

  const MemTrackerPtr& mem_tracker() const {
    return mem_tracker_;
  }

  const MemTrackerPtr& metadata_mem_tracker() const {
    return metadata_mem_tracker_;
  }

  BlockCacheMetrics& metrics() const {
    return *metrics_;
  }

  size_t capacity() const;

  BlockCacheHandle Insert(CachedBlock& block, bool retain);
  BlockCacheHandle Lookup(CachedBlock& block);
  void Erase(CachedBlock& block);
  void Release(BlockCacheHandle handle);

 private:
  Env& env_;
  const MemTrackerPtr mem_tracker_;
  const MemTrackerPtr metadata_mem_tracker_;
  std::unique_ptr<BlockCacheMetrics> metrics_;
  rocksdb::Cache& block_cache_;
};

Status WriteFooter();

} // namespace yb::hnsw
