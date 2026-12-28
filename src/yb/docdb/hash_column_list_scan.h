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

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "yb/common/common_fwd.h"
#include "yb/common/read_hybrid_time.h"

#include "yb/dockv/dockv_fwd.h"

#include "yb/util/slice.h"
#include "yb/util/status_fwd.h"
#include "yb/util/yb_partition.h"

// Reads of hash-column IN lists sent as PgsqlReadRequestPB.column_lists: DocDB walks the cartesian
// product of the lists in chunks and scans the keys of each chunk as encoded_hash_keys.

namespace yb::docdb {

// Cap on the permutations one chunk of a hash-column IN list keeps for one iterator to scan.
inline constexpr size_t kHashColumnListChunkCap = size_t{1} << 16;

// Cap on the permutations one growing chunk visits. The walk hashes every permutation it visits,
// and the deadline is checked only between chunks. Few permutations may land in a narrow hash
// range or a tablet, so without this cap one chunk could hash the whole product.
inline constexpr uint64_t kHashColumnListVisitCap = uint64_t{1} << 20;

// Checks the shape of column_lists from a request: one non-empty list per hash key column, and a
// product that fits in uint64_t. Returns the size of the product.
Result<uint64_t> HashColumnListsProduct(
    const LWPgsqlHashColumnListsPB& column_lists, size_t num_hash_key_columns);

// The chunk of a hash-column IN list for one iterator to scan: the linear index range [begin, end)
// over the cartesian product, where the last column is the fast digit. Only permutations whose
// yb_hash_code is in [hash_lo, hash_end) and in the request's hash range are kept;
// [hash_lo, hash_end) is the tablet's hash range, which after a split is narrower than the
// request's. Without end, the chunk grows until key_budget of those permutations are found
// (0 means kHashColumnListChunkCap) or it has visited kHashColumnListVisitCap. A set end is rebuilt
// as-is, so a resumed chunk cannot grow past the range that produced next_row_key.
struct HashColumnListChunk {
  uint64_t begin = 0;
  std::optional<uint64_t> end;
  size_t key_budget = 0;
  uint32_t hash_lo = 0;
  uint32_t hash_end = YBPartition::kMaxHashCode + 1u;
};

// The chunk that was expanded: the linear index range [begin, end). exhausted means end is past
// the last permutation.
struct HashColumnListCursor {
  uint64_t begin = 0;
  uint64_t end = 0;
  bool exhausted = true;
};

struct HashColumnListChunkRequest {
  // A copy of the request without column_lists, with the chunk's permutations in range as
  // encoded_hash_keys: one encoded yb_hash_code and hash column values per permutation, which the
  // scan spec decodes into its option group. Null when no permutation of the chunk is in range.
  LWPgsqlReadRequestPB* request = nullptr;
  HashColumnListCursor cursor;
};

// A copy of request without column_lists on arena, for ExpandHashColumnListChunk to copy per chunk.
LWPgsqlReadRequestPB* NewHashColumnListBaseRequest(
    const LWPgsqlReadRequestPB& request, ThreadSafeArena& arena);

// Expands one chunk of request.column_lists() into a request for one iterator, allocated on arena.
// The request is a copy of base_request, which must be request without column_lists; when null,
// request is copied and its column_lists cleared.
Result<HashColumnListChunkRequest> ExpandHashColumnListChunk(
    const Schema& schema, const LWPgsqlReadRequestPB& request, const HashColumnListChunk& chunk,
    ThreadSafeArena& arena, const LWPgsqlReadRequestPB* base_request = nullptr);

// A column_lists position for the hash codes [hash_lo, hash_end): the chunk [begin, end) and the
// row key to seek to inside it. end and row_key are set together, when the page ended inside the
// chunk. See PgsqlHashColumnListPositionPB.
struct HashColumnListPosition {
  uint32_t hash_lo = 0;
  uint32_t hash_end = 0;
  uint64_t begin = 0;
  std::optional<uint64_t> end;
  Slice row_key;
};

// The column_lists part of one ExecuteScalar call: which chunk of the cartesian product to read
// next, and the positions the next page or the next tablet resumes from. See
// PgsqlPagingStatePB.hash_column_list_position and hash_column_list_pending.
class HashColumnListScan {
 public:
  // partition is the serving tablet's. track_positions is request.return_paging_state().
  // paging_read_time is the read time to put in a paging state this scan writes.
  HashColumnListScan(
      const PgsqlReadRequestMsg& request, const Schema& schema, const dockv::Partition* partition,
      bool track_positions, const ReadHybridTime& paging_read_time);
  ~HashColumnListScan();

  // Validates the request's column_lists and positions the scan from its paging state. Returns
  // false when the tablet that reached the saved position has split and the request must first go
  // to a lower child: the response's paging state then routes it there.
  Result<bool> Start(PgsqlResponseMsg& response);

  // Expands the next chunk with at most remaining_rows keys in this tablet's hash range, or the
  // chunk cap when unset. Returns null when no key of the chunk is in range: nothing to scan.
  Result<PgsqlReadRequestMsg*> NextChunk(std::optional<size_t> remaining_rows);

  // Whether the chunk returned by the last NextChunk is the last one.
  bool exhausted() const { return cursor_.exhausted; }

  // Moves past the chunk returned by the last NextChunk.
  Status Advance();

  // Adds the positions to resume from to the response. stopped: the scan stopped before the end of
  // this tablet's keys; has_row_key: the response's paging state has a next_row_key inside the last
  // chunk. Returns whether the response has a paging state.
  bool FillPagingState(bool stopped, bool has_row_key, PgsqlResponseMsg& response);

 private:
  // The first page on this tablet: starts from the pending position that covers it, if any.
  Status StartFromPendingPosition();

  const PgsqlReadRequestMsg& request_;
  const Schema& schema_;
  const dockv::Partition* const partition_;
  const bool track_positions_;
  const ReadHybridTime paging_read_time_;
  // This tablet's hash range. Only permutations in it are expanded.
  uint32_t tablet_lo_ = 0;
  uint32_t tablet_end_ = YBPartition::kMaxHashCode + 1u;
  bool next_tablet_in_range_ = false;
  // The chunk to expand. Its end is set only when next_row_key resumes inside a chunk that was
  // already bounded; a new chunk leaves it unset and grows until the in-range budget is filled.
  HashColumnListChunk chunk_;
  // Positions of the hash ranges above this tablet, in hash order.
  std::vector<HashColumnListPosition> pending_positions_;
  // Takes the place of next_row_key for the first chunk when a tablet starts from a pending
  // position.
  Slice start_row_key_;
  bool first_chunk_ = true;
  HashColumnListCursor cursor_;
  // A chunk that leaves the row limit unfilled had keys with no rows. Doubling the floor bounds the
  // iterators built for a sparse list to O(log keys) instead of one per key under a small limit.
  size_t min_key_budget_ = 1;
  // The request without column_lists, copied once per scan. Each chunk request copies it, so a
  // chunk does not copy the lists.
  std::unique_ptr<ThreadSafeArena> base_arena_;
  LWPgsqlReadRequestPB* base_request_ = nullptr;
  // Own the last two chunk requests: the previous one until its iterator is replaced.
  std::unique_ptr<ThreadSafeArena> arena_;
  std::unique_ptr<ThreadSafeArena> previous_arena_;
};

}  // namespace yb::docdb
