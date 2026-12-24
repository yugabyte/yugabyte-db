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

#include "yb/docdb/hash_column_list_scan.h"

#include <algorithm>
#include <limits>
#include <string>

#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/partition.h"

#include "yb/gutil/casts.h"

#include "yb/util/memory/arena.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"

namespace yb::docdb {

namespace {

// A position from the paging state. hash_column_list_position carries its row key in next_row_key
// and pending positions carry their own, so row_key is given by the caller.
HashColumnListPosition HashColumnListPositionFromPB(
    const LWPgsqlHashColumnListPositionPB& pb, Slice row_key) {
  HashColumnListPosition position;
  position.hash_lo = pb.hash_lo();
  position.hash_end = pb.hash_end();
  position.begin = pb.begin();
  if (pb.has_end() && !row_key.empty()) {
    position.end = pb.end();
    position.row_key = row_key;
  }
  return position;
}

// Rejects a malformed column_lists request with InvalidArgument before anything is expanded.
// Without this, the scan spec would read it as a scan with no rows or, worse, with no hash
// constraint.
Status ValidateHashColumnLists(const PgsqlReadRequestMsg& request, size_t num_hash_key_columns) {
  const auto product = VERIFY_RESULT(
      HashColumnListsProduct(request.column_lists(), num_hash_key_columns));
  // DocDB takes either a fixed hash key or column_lists.
  SCHECK(request.partition_column_values().empty(), InvalidArgument,
         "column_lists together with partition_column_values");
  // DocDB fills encoded_hash_keys from column_lists for each chunk.
  SCHECK(!request.has_encoded_hash_keys(), InvalidArgument,
         "column_lists together with encoded_hash_keys");
  // Rows come back in key order only within one chunk, so a scan that needs order cannot use
  // column_lists. CanPushHashColumnLists keeps such scans on the permutation path.
  SCHECK(!request.has_is_forward_scan(), InvalidArgument,
         "column_lists on a request with a scan direction");
  if (!request.has_paging_state()) {
    return Status::OK();
  }
  const auto check_position = [product](const LWPgsqlHashColumnListPositionPB& pb) -> Status {
    SCHECK(pb.begin() <= product && (!pb.has_end() || (pb.begin() <= pb.end() &&
                                                        pb.end() <= product)),
           InvalidArgument,
           Format("column_lists chunk [$0, $1) is outside [0, $2)",
                  pb.begin(), pb.has_end() ? pb.end() : product, product));
    SCHECK(pb.hash_lo() < pb.hash_end() &&
           pb.hash_end() <= dockv::PartitionSchema::kMaxPartitionKey + 1u,
           InvalidArgument,
           Format("column_lists position hash range [$0, $1)", pb.hash_lo(), pb.hash_end()));
    return Status::OK();
  };
  const auto& paging_state = request.paging_state();
  if (paging_state.has_hash_column_list_position()) {
    RETURN_NOT_OK(check_position(paging_state.hash_column_list_position()));
  }
  for (const auto& pending : paging_state.hash_column_list_pending()) {
    RETURN_NOT_OK(check_position(pending));
  }
  return Status::OK();
}

void HashColumnListPositionToPB(
    const HashColumnListPosition& position, LWPgsqlHashColumnListPositionPB& pb) {
  pb.set_hash_end(position.hash_end);
  pb.set_begin(position.begin);
  if (position.end) {
    pb.set_end(*position.end);
    pb.dup_row_key(position.row_key);
  }
}

// Hash codes [lo, end) of a tablet. end is one past kMaxPartitionKey for the last tablet.
std::pair<uint32_t, uint32_t> TabletHashRange(const dockv::Partition& partition) {
  const auto& start = partition.partition_key_start();
  const auto& end = partition.partition_key_end();
  return {
      start.empty() ? 0 : dockv::PartitionSchema::DecodeMultiColumnHashValue(start),
      end.empty() ? dockv::PartitionSchema::kMaxPartitionKey + 1u
                  : dockv::PartitionSchema::DecodeMultiColumnHashValue(end)};
}

}  // namespace

Result<uint64_t> HashColumnListsProduct(
    const LWPgsqlHashColumnListsPB& column_lists, size_t num_hash_key_columns) {
  SCHECK_GT(num_hash_key_columns, 0U, InvalidArgument,
            "column_lists on a table without hash key columns");
  SCHECK_EQ(column_lists.column_list().size(), num_hash_key_columns, InvalidArgument,
            "column_lists does not have one list per hash key column");
  uint64_t product = 1;
  for (const auto& list_val : column_lists.column_list()) {
    const uint64_t size = list_val.list_value().elems().size();
    SCHECK_GT(size, 0U, InvalidArgument, "column_lists has an empty hash column list");
    SCHECK_LE(product, std::numeric_limits<uint64_t>::max() / size, InvalidArgument,
              "hash column list product does not fit in uint64");
    product *= size;
  }
  return product;
}

LWPgsqlReadRequestPB* NewHashColumnListBaseRequest(
    const LWPgsqlReadRequestPB& request, ThreadSafeArena& arena) {
  auto* result = arena.NewArenaObject<LWPgsqlReadRequestPB>(request);
  result->clear_column_lists();
  return result;
}

Result<HashColumnListChunkRequest> ExpandHashColumnListChunk(
    const Schema& schema, const LWPgsqlReadRequestPB& request, const HashColumnListChunk& chunk,
    ThreadSafeArena& arena, const LWPgsqlReadRequestPB* base_request) {
  const size_t num_hash = schema.num_hash_key_columns();
  const auto product = VERIFY_RESULT(HashColumnListsProduct(request.column_lists(), num_hash));
  SCHECK(chunk.begin <= product && (!chunk.end || (chunk.begin <= *chunk.end &&
                                                    *chunk.end <= product)),
         IllegalState,
         Format("Hash column list chunk [$0, $1) is outside [0, $2)",
                chunk.begin, chunk.end.value_or(product), product));

  std::vector<std::vector<const LWQLValuePB*>> col_values;
  col_values.reserve(num_hash);
  for (const auto& list_val : request.column_lists().column_list()) {
    auto& values = col_values.emplace_back();
    for (const auto& elem : list_val.list_value().elems()) {
      values.push_back(&elem);
    }
  }

  // The inclusive hash range to keep: the request's range intersected with the tablet's. After a
  // split the request still carries the parent's range, and permutations that hash to the sibling
  // would otherwise use up the key budget. Compared as int64_t, so a request hash code outside
  // uint16_t narrows the range instead of wrapping.
  const int64_t lo = std::max<int64_t>(request.hash_code(), chunk.hash_lo);
  const int64_t hi = std::min<int64_t>(
      request.has_max_hash_code() ? request.max_hash_code() : int32_t{YBPartition::kMaxHashCode},
      int64_t{chunk.hash_end} - 1);

  // A fixed end is the chunk that produced next_row_key. Growing it would add keys that sort
  // before that row and the seek would skip them.
  const bool grow = !chunk.end.has_value();
  // A growing chunk also stops after kHashColumnListVisitCap permutations, so ExecuteScalar checks
  // the deadline before the next one.
  const uint64_t limit_end = grow
      ? std::min(product - chunk.begin, kHashColumnListVisitCap) + chunk.begin
      : *chunk.end;
  size_t budget = chunk.key_budget;
  if (budget == 0 || budget > kHashColumnListChunkCap) {
    budget = kHashColumnListChunkCap;
  }

  // Created on the first permutation in range.
  LWPgsqlReadRequestPB* result = nullptr;
  LWPgsqlEncodedKeysPB* keys = nullptr;
  dockv::KeyBytes key;

  // Linear index of the cartesian product. The last column is the fast digit, so consecutive
  // indexes tile the lists: the next chunk starts where this one ended. pggate's
  // InPermutationGenerator walks the same product with the first column fastest. Nothing depends
  // on the two orders matching: pggate walks permutations only to pick tablets, and the linear
  // index is carried only in the paging state that DocDB reads back.
  // Decode the start index once, then step pos like an odometer.
  std::vector<size_t> pos(num_hash);
  uint64_t rest = chunk.begin;
  for (size_t c = num_hash; c-- > 0; ) {
    pos[c] = static_cast<size_t>(rest % col_values[c].size());
    rest /= col_values[c].size();
  }
  std::vector<const LWQLValuePB*> values(num_hash);
  size_t num_in_range = 0;
  uint64_t index = chunk.begin;
  while (index < limit_end) {
    for (size_t c = 0; c < num_hash; ++c) {
      values[c] = col_values[c][pos[c]];
    }
    const uint16_t hash_code = dockv::PartitionSchema::PgsqlHashCode(values);
    const bool in_range = lo <= hash_code && hash_code <= hi;
    if (in_range) {
      if (!result) {
        result = base_request ? arena.NewArenaObject<LWPgsqlReadRequestPB>(*base_request)
                              : NewHashColumnListBaseRequest(request, arena);
        keys = result->mutable_encoded_hash_keys();
        for (size_t c = 0; c < num_hash; ++c) {
          keys->add_column_ids(schema.column_id(c).rep());
        }
      }
      // The same encoding as a DocKey prefix, so the keys sort in key order. Hash columns are
      // ascending, as in DocPgsqlScanSpec::get_sorting_type.
      key.Clear();
      dockv::AppendHash(hash_code, &key);
      for (size_t c = 0; c < num_hash; ++c) {
        dockv::KeyEntryValue::FromQLValuePBForKey(*values[c], SortingType::kAscending)
            .AppendToKey(&key);
      }
      keys->add_dup_keys(key.AsSlice());
    }
    ++index;
    for (size_t c = num_hash; c-- > 0 && ++pos[c] == col_values[c].size(); ) {
      pos[c] = 0;
    }
    if (in_range && grow && ++num_in_range == budget) {
      break;
    }
  }

  return HashColumnListChunkRequest {
    .request = result,
    .cursor = {
      .begin = chunk.begin,
      .end = index,
      .exhausted = index >= product,
    },
  };
}

HashColumnListScan::HashColumnListScan(
    const PgsqlReadRequestMsg& request, const Schema& schema, const dockv::Partition* partition,
    bool track_positions, const ReadHybridTime& paging_read_time)
    : request_(request), schema_(schema), partition_(partition),
      track_positions_(track_positions), paging_read_time_(paging_read_time) {
  if (partition_) {
    std::tie(tablet_lo_, tablet_end_) = TabletHashRange(*partition_);
  }
}

HashColumnListScan::~HashColumnListScan() = default;

Result<bool> HashColumnListScan::Start(PgsqlResponseMsg& response) {
  RETURN_NOT_OK(ValidateHashColumnLists(request_, schema_.num_hash_key_columns()));
  const auto* saved = request_.has_paging_state() ? &request_.paging_state() : nullptr;
  // The position this page resumes from, if the previous page was on this tablet's hash range or
  // on the range it split from.
  std::optional<HashColumnListPosition> saved_position;
  if (saved && saved->has_hash_column_list_position()) {
    saved_position = HashColumnListPositionFromPB(
        saved->hash_column_list_position(), saved->next_row_key());
    chunk_.begin = saved_position->begin;
    chunk_.end = saved_position->end;
  }
  if (!track_positions_) {
    return true;
  }

  // A tablet can split while a column_lists read is part way through. See
  // PgsqlPagingStatePB.hash_column_list_pending for how the children resume.
  SCHECK(partition_, IllegalState, "column_lists read without the tablet partition");
  const uint32_t read_hi = request_.has_max_hash_code()
      ? request_.max_hash_code() : dockv::PartitionSchema::kMaxPartitionKey;
  next_tablet_in_range_ = read_hi >= tablet_end_;
  if (saved) {
    for (const auto& pb : saved->hash_column_list_pending()) {
      pending_positions_.push_back(HashColumnListPositionFromPB(pb, pb.row_key()));
    }
  }
  if (saved_position) {
    const uint32_t position_lo = saved_position->hash_lo;
    const uint32_t position_end = saved_position->hash_end;
    if (position_lo == tablet_lo_ && position_end == tablet_end_) {
      return true;
    }
    // The tablet that reached this position has split. Tablets only split, so this tablet is one
    // of its children.
    SCHECK(position_lo <= tablet_lo_ && tablet_end_ <= position_end, IllegalState,
           Format("column_lists position of hash range [$0, $1) on tablet [$2, $3)",
                  position_lo, position_end, tablet_lo_, tablet_end_));
    // The position now applies to every child, so it becomes the first pending position.
    pending_positions_.insert(pending_positions_.begin(), *saved_position);
    if (position_lo < tablet_lo_) {
      // A follow-up is routed by the hash of next_row_key, so it skipped the children below this
      // one. Send it to the lowest child, which reads first.
      // Always set the key, even the empty one of the first tablet: without it
      // Tablet::CreatePagingStateForRead switches the request to the next tablet.
      auto& paging_state = *response.mutable_paging_state();
      paging_state.dup_next_partition_key(
          position_lo > 0
              ? dockv::PartitionSchema::EncodeMultiColumnHashValue(
                    narrow_cast<uint16_t>(position_lo))
              : std::string());
      for (const auto& pending : pending_positions_) {
        HashColumnListPositionToPB(pending, *paging_state.add_hash_column_list_pending());
      }
      paging_read_time_.AddToPB(&paging_state);
      return false;
    }
  }
  RETURN_NOT_OK(StartFromPendingPosition());
  return true;
}

Status HashColumnListScan::StartFromPendingPosition() {
  // A range with no pending position starts at the first chunk.
  chunk_ = {};
  while (!pending_positions_.empty() && pending_positions_.front().hash_end <= tablet_lo_) {
    pending_positions_.erase(pending_positions_.begin());
  }
  if (pending_positions_.empty()) {
    return Status::OK();
  }
  const auto position = pending_positions_.front();
  SCHECK_LE(tablet_end_, position.hash_end, IllegalState,
            "Tablet spans two column_lists position ranges");
  if (position.hash_end == tablet_end_) {
    pending_positions_.erase(pending_positions_.begin());
  }
  chunk_.begin = position.begin;
  if (!position.end) {
    return Status::OK();
  }
  const auto key_hash = VERIFY_RESULT(dockv::DocKey::DecodeHash(position.row_key));
  if (key_hash >= tablet_end_) {
    // This tablet's keys in [begin, end) sort before row_key, so they were returned before the
    // split.
    chunk_.begin = *position.end;
  } else if (key_hash >= tablet_lo_) {
    // The page ended inside this tablet's part of the chunk.
    chunk_.end = position.end;
    start_row_key_ = position.row_key;
  }
  // Otherwise this tablet's keys in [begin, end) sort after row_key and none was returned, so the
  // tablet reads the whole chunk.
  return Status::OK();
}

Result<PgsqlReadRequestMsg*> HashColumnListScan::NextChunk(std::optional<size_t> remaining_rows) {
  chunk_.key_budget = remaining_rows ? std::max(*remaining_rows, min_key_budget_) : 0;
  chunk_.hash_lo = tablet_lo_;
  chunk_.hash_end = tablet_end_;
  if (!base_request_) {
    // One copy of the request without column_lists per scan. Each chunk copies only this.
    base_arena_ = std::make_unique<ThreadSafeArena>();
    base_request_ = NewHashColumnListBaseRequest(request_, *base_arena_);
  }
  auto arena = std::make_unique<ThreadSafeArena>();
  const auto expanded = VERIFY_RESULT(ExpandHashColumnListChunk(
      schema_, request_, chunk_, *arena, base_request_));
  previous_arena_ = std::move(arena_);
  arena_ = std::move(arena);
  cursor_ = expanded.cursor;
  auto* request = expanded.request;
  // The iterator seeks to the request's next_row_key. Only the first chunk of a page resumes from a
  // row key: a later chunk's keys may sort before the previous chunk's row key.
  if (request && !first_chunk_ && request->has_paging_state()) {
    request->mutable_paging_state()->clear_next_row_key();
  } else if (request && first_chunk_ && !start_row_key_.empty()) {
    request->mutable_paging_state()->dup_next_row_key(start_row_key_);
  }
  first_chunk_ = false;
  return request;
}

Status HashColumnListScan::Advance() {
  SCHECK_NE(cursor_.end, chunk_.begin, IllegalState, "Hash column list chunk did not advance");
  chunk_.begin = cursor_.end;
  chunk_.end.reset();
  // ExpandHashColumnListChunk clamps the budget to the chunk cap, so stop doubling there.
  if (min_key_budget_ < kHashColumnListChunkCap) {
    min_key_budget_ *= 2;
  }
  return Status::OK();
}

bool HashColumnListScan::FillPagingState(
    bool stopped, bool has_row_key, PgsqlResponseMsg& response) {
  if (!track_positions_) {
    return has_row_key;
  }
  bool has_paging_state = has_row_key;
  if (stopped && (has_row_key || !cursor_.exhausted)) {
    auto& paging_state = *response.mutable_paging_state();
    auto& position = *paging_state.mutable_hash_column_list_position();
    position.set_hash_lo(tablet_lo_);
    position.set_hash_end(tablet_end_);
    if (has_row_key) {
      // next_row_key is inside this chunk. The next page must rebuild the same range: a larger
      // budget would add keys that sort before next_row_key, and the seek would never read them.
      position.set_begin(cursor_.begin);
      position.set_end(cursor_.end);
    } else {
      // The chunk ended on the row limit, so there is no next row key. begin is the next chunk.
      position.set_begin(cursor_.end);
      // Route the follow-up back to this tablet; after a split the request's hash bounds span
      // several tablets. column_lists scans are forward (ValidateHashColumnLists), so the key is
      // the tablet's inclusive start (see Tablet::NextReadPartitionKey). Set it even when it is
      // empty (first tablet): without next_partition_key or next_row_key,
      // Tablet::CreatePagingStateForRead switches to the next tablet or drops the paging state.
      paging_state.dup_next_partition_key(partition_->partition_key_start());
      paging_read_time_.AddToPB(&paging_state);
      has_paging_state = true;
    }
  }
  if (!has_paging_state && next_tablet_in_range_) {
    // Done with this tablet. Start the next one from its pending position. Without a paging state
    // here, CreatePagingStateForRead would start it from the first chunk.
    auto& paging_state = *response.mutable_paging_state();
    paging_state.dup_next_partition_key(partition_->partition_key_end());
    paging_read_time_.AddToPB(&paging_state);
    has_paging_state = true;
  }
  if (has_paging_state) {
    auto& paging_state = *response.mutable_paging_state();
    for (const auto& pending : pending_positions_) {
      HashColumnListPositionToPB(pending, *paging_state.add_hash_column_list_pending());
    }
  }
  return has_paging_state;
}

}  // namespace yb::docdb
