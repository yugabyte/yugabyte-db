//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under the BSD-style license found in the
//  LICENSE file in the root directory of this source tree. An additional grant
//  of patent rights can be found in the PATENTS file in the same directory.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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
// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#pragma once

#include <stdint.h>

#include <memory>
#include <string>
#include <utility>

#include "yb/rocksdb/immutable_options.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/status_fwd.h"
#include "yb/rocksdb/table/table_reader.h"

#include "yb/util/strongly_typed_bool.h"

namespace rocksdb {

class Block;
class BlockIter;
class BlockHandle;
class Cache;
class FilterBlockReader;
class BlockBasedFilterBlockReader;
class FullFilterBlockReader;
class Footer;
class InternalKeyComparator;
class Iterator;
class TableCache;
class TableReader;
struct BlockBasedTableOptions;
struct EnvOptions;
struct ReadOptions;
class GetContext;
class InternalIterator;
class IndexReader;

// Index reader special unique pointer to control the instance's way of deletion. Can be removed
// when https://github.com/yugabyte/yugabyte-db/issues/4720 is resolved.
using IndexReaderDeleter = std::function<void(IndexReader*)>;
using IndexReaderCleanablePtr = std::unique_ptr<IndexReader, IndexReaderDeleter>;

enum class DataIndexLoadMode {
  // Preload on Open, store in block cache or in table reader depending on
  // BlockBasedTableOptions::cache_index_and_filter_blocks.
  PRELOAD_ON_OPEN,
  // Load on first data index access, store in block cache or in table reader depending on
  // BlockBasedTableOptions::cache_index_and_filter_blocks.
  LAZY,
  // Don't preload data index, access as needed, use block cache if available.
  USE_CACHE
};

enum class PrefetchFilter {
  YES,
  NO
};

YB_DEFINE_ENUM(BlockType, (kData)(kIndex));

// Per-iterator cache of the last-resolved fixed-size bloom filter block. Defined in
// block_based_table_reader.cc; declared here so BloomFilterAwareFileFilter and BlockBasedTable
// can type their signatures against it.
struct FilterBlockCache;

// See ReadOptions::common_user_key_for_filter for requirements for the user key.
class BloomFilterAwareFileFilter : public IteratorFilter {
 public:
  // policy_groups - which groups of filter policies to check, see FilterPolicy::GroupMask(). For
  // not checked groups, we always look into SST files with their bloom filters for correctness.
  explicit BloomFilterAwareFileFilter(FilterGroupsMask policy_groups)
      : policy_groups_(policy_groups) {}

  bool Filter(
      const QueryOptions& options, Slice user_key, FilterKeyCache* filter_key_cache,
      FilterBlockCache* filter_cache, void* context) const override {
    return Filter(
        options, user_key, filter_key_cache, filter_cache, static_cast<TableReader*>(context));
  }

  bool Filter(
      const QueryOptions& options, Slice user_key, FilterKeyCache* filter_key_cache,
      FilterBlockCache* filter_cache, TableReader* reader) const;

  FilterGroupsMask policy_groups() const { return policy_groups_; }

 private:
  const FilterGroupsMask policy_groups_;
};

class BinarySearchIndexReader;

// A Table is a sorted map from strings to strings.  Tables are
// immutable and persistent.  A Table may be safely accessed from
// multiple threads without external synchronization.
class BlockBasedTable : public TableReader {
 public:
  // No copying allowed
  explicit BlockBasedTable(const TableReader&) = delete;
  void operator=(const TableReader&) = delete;

  // Attempt to open the table that is stored in bytes [0..base_file_size) of "base_file" (may be
  // only metadata and data will be read from separate file passed via SetDataFileReader), and read
  // the metadata entries necessary to allow retrieving data from the table.
  //
  // If successful, returns ok and sets "*table_reader" to the newly opened table. The client
  // should delete "*table_reader" when no longer needed. If there was an error while initializing
  // the table, sets "*table_reader" to nullptr and returns a non-ok status.
  //
  // base_file must remain live while this Table is in use.
  // data_index_load_mode can be used to control loading of data index (see DataIndexLoadMode
  // description).
  // prefetch_filter can be used to disable prefetching of filter blocks at startup. For fixed-size
  // bloom filter only filter index could be prefetched.
  // skip_filters Disables loading/accessing the filter block. Overrides prefetch_filter, so filter
  //   will be skipped if both are set.
  static Status Open(
      const ImmutableCFOptions& ioptions,
      const EnvOptions& env_options,
      const BlockBasedTableOptions& table_options,
      const InternalKeyComparatorPtr& internal_key_comparator,
      std::unique_ptr<RandomAccessFileReader>&& base_file,
      uint64_t base_file_size,
      std::unique_ptr<TableReader>* table_reader,
      DataIndexLoadMode data_index_load_mode = DataIndexLoadMode::LAZY,
      PrefetchFilter prefetch_filter = PrefetchFilter::YES,
      bool skip_filters = false);

  bool IsSplitSst() const override { return true; }

  const FilterPolicy* filter_policy() const override;

  void SetDataFileReader(std::unique_ptr<RandomAccessFileReader>&& data_file) override;

  bool PrefixMayMatch(const ReadOptions& read_options, const Slice& internal_key);

  // Returns a new iterator over the table contents.
  // The result of NewIterator() is initially invalid (caller must
  // call one of the Seek methods on the iterator before using it).
  // skip_filters Disables loading/accessing the filter block
  // skip_corrupt_data_blocks_unsafe See CompactRangeOptions::skip_corrupt_data_blocks_unsafe
  InternalIterator* NewIterator(
      const ReadOptions&, Arena* arena = nullptr, bool skip_filters = false,
      SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe =
          SkipCorruptDataBlocksUnsafe::kFalse) override;

  // @param skip_filters Disables loading/accessing the filter block.
  // key should be internal key in case bloom filters are used.
  Status Get(
      const ReadOptions& read_options, const Slice& key, GetContext* get_context,
      bool skip_filters = false) override;

  // Pre-fetch the disk blocks that correspond to the key range specified by
  // (kbegin, kend). The call will return return error status in the event of
  // IO or iteration error.
  Status Prefetch(const Slice* begin, const Slice* end) override;

  // Given a key, return an approximate byte offset in the file where
  // the data for that key begins (or would begin if the key were
  // present in the file).  The returned value is in terms of file
  // bytes, and so includes effects like compression of the underlying data.
  // If the key is greater than the last key in the file, return the approximate
  // end of the data (see ApproximateOffsetOfDataEnd).
  uint64_t ApproximateOffsetOf(const Slice& key) override;

  // Given a key, return the byte offset of the smallest key in the file that is greater than or
  // equal to the given key.
  yb::Result<uint64_t> SeekOffsetOf(const Slice& key) override;

  // Returns approximate offset of the end of all data blocks.
  uint64_t ApproximateOffsetOfDataEnd() const override;

  // Returns true if the block for the specified key is in cache.
  // REQUIRES: key is in this table && block cache enabled
  bool TEST_KeyInCache(const ReadOptions& options, const Slice& key);

  // Set up the table for Compaction. Might change some parameters with
  // posix_fadvise
  void SetupForCompaction() override;

  std::shared_ptr<const TableProperties> GetTableProperties() const override;

  size_t ApproximateMemoryUsage() const override;

  // convert SST file to a human readable form
  Status DumpTable(WritableFile* out_file) override;

  InternalIterator* NewIndexIterator(const ReadOptions& read_options) override;

  DataBlockAwareIndexInternalIterator* NewDataBlockAwareIndexIterator(
      const ReadOptions& read_options) override;

  const ImmutableCFOptions& ioptions();

  yb::Result<std::string> GetMiddleKey(Slice lower_bound_key) override;

  yb::Result<std::string> GetMiddleKeyWithinBounds(
      Slice lower_bound_key, Slice upper_bound_key) override;

  yb::Result<uint32_t> TEST_GetBlockNumRestarts(
      const ReadOptions& ro, const Slice index_value, BlockType block_type);

  ~BlockBasedTable();

  bool TEST_filter_block_preloaded() const;
  bool TEST_index_reader_loaded() const;

  // Helper function to correctly release index reader. Can be replaced with direct call to
  // GetIndexReader() when https://github.com/yugabyte/yugabyte-db/issues/4720 is resolved.
  yb::Result<IndexReaderCleanablePtr> TEST_GetIndexReader();

 private:
  struct BlockRetrievalInfo;

  template <class TValue>
  struct CachableEntry;

  struct FileReaderWithCachePrefix;

  struct Rep;
  Rep* rep_;

  class BlockEntryIteratorState;
  class IndexIteratorHolder;

  // Returns the middle key of the single data block that lower_bound_internal_key resolves to in
  // the index. That key can be below lower_bound_internal_key: the bound only selects the block,
  // and blocks are indexed by their last key, so the block can begin below the bound.
  // Returns Incomplete if the block holds one record, leaving no middle to pick.
  yb::Result<std::string> GetFirstDataBlockMiddleKey(Slice lower_bound_internal_key);

  // Returns filter block handle for fixed-size bloom filter using filter index and filter key.
  // On success, also returns the inclusive upper bound (filter_block_key_upper_bound) of the key
  // range covered by the returned filter block. Slices returned via out-params point into
  // filter_index_iter's internal buffer and are invalidated by any subsequent movement of that
  // iterator - copy them before re-seeking.
  Status GetFixedSizeFilterBlockHandle(
      BlockIter& filter_index_iter, Slice filter_key, BlockHandle& filter_block_handle,
      Slice& filter_block_key_upper_bound, Statistics* statistics) const;

  // Returns key to be added to filter or verified against filter based on internal_key.
  Slice GetFilterKeyFromInternalKey(Slice internal_key) const;

  // Returns key to be added to filter or verified against filter based on user_key.
  // filter_key_cache could be reused only with the same user key.
  Slice GetFilterKeyFromUserKey(Slice user_key, FilterKeyCache* filter_key_cache) const;
  Slice GetFilterKeyFromUserKey(Slice user_key) const;

  // If `no_io == true`, we will not try to read filter/index from sst file (except fixed-size
  // filter blocks) were they not present in cache yet.
  // filter_key is only required when using fixed-size bloom filter in order to use the filter index
  // to get the correct filter block.
  // Note: even if we check prefix match we still need to get filter based on filter_key, not its
  // prefix, because prefix for the key goes to the same filter block as key itself.
  CachableEntry<FilterBlockReader> GetFilter(
      const QueryOptions& options, const Slice* filter_key = nullptr,
      FilterBlockCache* filter_block_cache = nullptr) const;

  // Returns index reader.
  // If index reader is not stored in either block or internal cache:
  // - If read_options.read_tier == kBlockCacheTier: Status::Incomplete error will be returned.
  // - If read_options.read_tier != kBlockCacheTier: new index reader will be created and cached.
  yb::Result<CachableEntry<IndexReader>> GetIndexReader(const ReadOptions& read_options);

  // Get the iterator from the index reader.
  // If input_iter is not set, return new Iterator
  // If input_iter is set, update it and return:
  //  - newly created data index iterator in case it was created (if we use multi-level data index,
  //    input_iter is an iterator of the top level index, but not the whole index iterator).
  //  - nullptr if input_iter is a data index iterator and no new iterators were created.
  //
  // Note: ErrorIterator with error will be returned if GetIndexReader returned an error.
  InternalIterator* NewIndexIterator(
      const ReadOptions& read_options, BlockIter* input_iter);

  // Read block cache from block caches (if set): block_cache and
  // block_cache_compressed.
  // On success, Status::OK with be returned and @block will be populated with
  // pointer to the block as well as its block handle.
  static Status GetDataBlockFromCache(
      const Slice& block_cache_key, const Slice& compressed_block_cache_key,
      Cache* block_cache, Cache* block_cache_compressed, Statistics* statistics,
      const ReadOptions& read_options, BlockBasedTable::CachableEntry<Block>* block,
      uint32_t format_version, BlockType block_type,
      const std::shared_ptr<yb::MemTracker>& mem_tracker);

  // Put a raw block (maybe compressed) to the corresponding block caches.
  // This method will perform decompression against raw_block if needed and then
  // populate the block caches.
  // On success, Status::OK will be returned; also @block will be populated with
  // uncompressed block and its cache handle.
  //
  // REQUIRES: raw_block is heap-allocated. PutDataBlockToCache() will be
  // responsible for releasing its memory if error occurs.
  static Status PutDataBlockToCache(
      const Slice& block_cache_key, const Slice& compressed_block_cache_key,
      Cache* block_cache, Cache* block_cache_compressed,
      const ReadOptions& read_options, Statistics* statistics,
      CachableEntry<Block>* block, Block* raw_block, uint32_t format_version,
      const std::shared_ptr<yb::MemTracker>& mem_tracker);

  // Calls (*handle_result)(arg, ...) repeatedly, starting with the entry found
  // after a call to Seek(key), until handle_result returns false.
  // May not make such a call if filter policy says that key is not present.
  friend class TableCache;
  friend class BlockBasedTableBuilder;
  friend class BloomFilterAwareFileFilter;

  void ReadMeta(const Footer& footer);

  // Create a index reader based on the index type stored in the table.
  // Optionally, user can pass a preloaded meta_index_iter for the index that
  // need to access extra meta blocks for index construction. This parameter
  // helps avoid re-reading meta index block if caller already created one.
  yb::Result<std::unique_ptr<IndexReader>> CreateDataBlockIndexReader(
      InternalIterator* preloaded_meta_index_iter = nullptr);

  // Converts an index entry (i.e. an encoded BlockHandle) into an iterator over the contents of
  // a corresponding block (data block or lower level index block). Updates and returns input_iter
  // if the one is specified, or returns a new iterator.
  BlockIter* NewBlockIterator(
      const ReadOptions& ro, const Slice index_value, BlockType block_type,
      BlockIter* input_iter = nullptr);
  BlockIter* NewBlockIterator(
      const ReadOptions& ro, CachableEntry<Block>* block, BlockType block_type,
      BlockIter* input_iter);

  bool NonBlockBasedFilterKeyMayMatch(
      FilterBlockReader* filter, Slice filter_key, Statistics* statistics) const;

  Status ReadPropertiesBlock(InternalIterator* meta_iter);

  Status SetupIteratorFilter(InternalIterator* meta_iter);

  // Read the meta block from sst.
  static Status ReadMetaBlock(
      Rep* rep, std::unique_ptr<Block>* meta_block, std::unique_ptr<InternalIterator>* iter);

  // Create the filter from the filter block.
  static FilterBlockReader* ReadFilterBlock(const BlockHandle& filter_block, Rep* rep,
      size_t* filter_size = nullptr, Statistics* statistics = nullptr);

  // CreateFilterIndexReader from sst
  yb::Result<std::unique_ptr<BinarySearchIndexReader>> CreateFilterIndexReader();

  // Helper function to setup the cache key's prefix for block of file passed within a reader
  // instance. Used for both data and metadata files.
  static void SetupCacheKeyPrefix(Rep* rep, FileReaderWithCachePrefix* reader_with_cache_prefix);

  FileReaderWithCachePrefix* GetBlockReader(BlockType block_type) const;
  KeyValueEncodingFormat GetKeyValueEncodingFormat(BlockType block_type) const;

  Status GetBlockRetrievalInfo(
      Slice index_value, const BlockType block_type, BlockRetrievalInfo *info);

  // Retrieves block from file system or cache.
  // NOTE! A caller is responsible for a block cleanup.
  yb::Result<CachableEntry<Block>> RetrieveBlock(
      const ReadOptions& ro, const Slice index_value, BlockType block_type);
  yb::Result<CachableEntry<Block>> GetBlockFromCache(
      const ReadOptions& ro, const BlockRetrievalInfo& info);
  yb::Result<CachableEntry<Block>> ReadBlockFromFileAndMaybePutToCache(
      const ReadOptions& ro, const BlockRetrievalInfo& info);

  explicit BlockBasedTable(Rep* rep) : rep_(rep) {}

  // Helper functions for DumpTable()
  Status DumpIndexBlock(WritableFile* out_file);
  Status DumpDataBlocks(WritableFile* out_file);

  template <typename IndexIteratorType>
  void RegisterCleanupForIndexIterator(
      const CachableEntry<IndexReader>& index_reader_entry, IndexIteratorType* iter);

  // Returns approximate middle key from the index, starting from the lower bound key if provided.
  // Key from the index might not match any key actually written to SST file, because keys could be
  // shortened and substituted before them are written into the index (see ShortenedIndexBuilder).
  yb::Result<std::string> GetIndexMiddleKey(Slice lower_bound_internal_key);
};

}  // namespace rocksdb
