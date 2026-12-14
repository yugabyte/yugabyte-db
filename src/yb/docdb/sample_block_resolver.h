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
#include <utility>
#include <vector>

#include "yb/docdb/key_bounds.h"

#include "yb/rocksdb/rocksdb_fwd.h"

#include "yb/util/kv_util.h"
#include "yb/util/slice.h"
#include "yb/util/status_fwd.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::docdb {

YB_STRONGLY_TYPED_BOOL(EqualKeyComesFirst);

// If encoded_key contains a full encoded DocKey, returns it. Otherwise returns encoded_key itself.
Slice TryExtractDocKey(Slice encoded_key);

// Returns the smallest key a table row can have in a tablet bounded below by lower_bound_key, which
// is lower_bound_key itself, or kMinRegularDbTableRowFirstByte if it is empty.
Slice TableRowsStart(Slice lower_bound_key);

using SampleBlock = std::pair<KeyBuffer, KeyBuffer>;

// Sample blocks split a tablet's key range into adjacent, non-overlapping ranges that ANALYZE
// samples rows from. The SPLIT_INTERSECTING_BLOCKS_V3 walk in GetSampleBlocks() builds them from
// the SST index entries of all the tablet's SST files in merged order. Each entry ends a sample
// block at TryExtractDocKey() of the entry's key. Each sample block starts where the one before it
// ends, or at the tablet's lower bound for the first one.
//
// The walk skips each SST file's last entry and one entry whose user key is TableRowsStart(), stops
// at the first entry whose DocKey is at or past the tablet's upper bound, and ends with a tail
// block that runs from the last bound to the tablet's upper bound. Sample blocks with equal bounds
// are empty and aren't sampled.
//
// SampleBlockResolver resolves positions of SST index entries into those sample blocks, so ANALYZE
// can pick sample blocks by position instead of walking the whole merged SST index.
//
// Items are the SST index entries the walk visits, numbered SST file by SST file, plus one item for
// the tail block. Resolve() returns an item's sample block if it is non-empty, and nullopt
// otherwise. Returning nullopt for an empty sample block, rather than the sample block of the entry
// before it, keeps every non-empty sample block equally likely to be picked. The merged SST index
// iterator orders equal keys in different SST files arbitrarily; the resolver orders them by SST
// file, which gives the same sample blocks.
//
// Init() and Resolve() return NotSupported if an SST file has a multi-level index without
// cumulative entry counts (see rocksdb_write_cumulative_index_entry_counts), or a single-level
// index with index_block_restart_interval > 1. The caller then walks the merged SST index.
//
// Not thread-safe: every call moves the SST files' index iterators.
class SampleBlockResolver {
 public:
  // `bounds` are the tablet's partition bounds as GetSampleBlocks() computes them, which also bound
  // the first and last sample blocks. `sst_files` must outlive the resolver.
  SampleBlockResolver(rocksdb::SstFileIndexIterators& sst_files, const KeyBounds& bounds);

  // Call once, before anything else.
  Status Init();

  // Includes the tail block's item and items whose sample blocks are empty. The number of non-empty
  // sample blocks is num_items() times the fraction of items Resolve() returns a sample block for.
  uint64_t num_items() const { return num_boundary_items_ + 1; }

  // Returns the sample block of the item at `position`, or nullopt if it is empty.
  Result<std::optional<SampleBlock>> Resolve(uint64_t position);

 private:
  struct File {
    rocksdb::DataBlockAwareIndexInternalIterator* iter = nullptr;
    // Positions of the file's items: [begin, end).
    uint64_t begin = 0;
    uint64_t end = 0;
    // Index keys at begin and end - 1.
    KeyBuffer first_key;
    KeyBuffer last_key;
  };

  static Status EntryExpected(const rocksdb::DataBlockAwareIndexInternalIterator& iter);

  // The key of the entry at `position`, which must be inside the file. Valid until `iter` moves.
  static Result<Slice> KeyAt(
      rocksdb::DataBlockAwareIndexInternalIterator* iter, uint64_t position);

  // Updates `lower`, the largest predecessor sample block bound so far. Returns false if the
  // predecessor's sample block bound is `upper`, so the item's sample block is empty.
  static bool AddPredecessor(Slice internal_key, Slice upper, std::optional<KeyBuffer>* lower);

  // The file and position in it of an item other than the tail block's.
  Result<std::pair<size_t, uint64_t>> Locate(uint64_t position) const;

  // Adds the item of files_[file_idx] right before `target` in merged order, like AddPredecessor().
  Result<bool> AddPredecessorInFile(
      size_t file_idx, Slice target, EqualKeyComesFirst equal_key_comes_first, Slice upper,
      std::optional<KeyBuffer>* lower);

  std::optional<SampleBlock> MakeSampleBlock(
      const std::optional<KeyBuffer>& lower, Slice upper) const;

  Result<std::optional<SampleBlock>> ResolveBoundary(size_t file_idx, uint64_t position);

  rocksdb::SstFileIndexIterators& sst_files_;
  const rocksdb::InternalKeyComparator& comparator_;
  const KeyBounds bounds_;
  // Files with items, in file order.
  std::vector<File> files_;
  // item_ends_[i] is the number of items in files_[0..i].
  std::vector<uint64_t> item_ends_;
  uint64_t num_boundary_items_ = 0;
  std::optional<KeyBuffer> tail_lower_;
};

} // namespace yb::docdb
