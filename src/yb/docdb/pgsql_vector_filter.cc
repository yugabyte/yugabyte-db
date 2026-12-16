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

#include "yb/docdb/pgsql_vector_filter.h"

#include <algorithm>

#include "yb/common/doc_hybrid_time.h"
#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/schema.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/pgsql_operation.h"

#include "yb/dockv/doc_vector_id.h"

#include "yb/util/enums.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/status_format.h"
#include "yb/util/strongly_typed_bool.h"

#include "yb/vector_index/vector_lsm_deletions.h"

DEFINE_RUNTIME_bool(vector_index_skip_filter_check, false,
    "Whether to skip filter check during vector index search.");

DEFINE_RUNTIME_bool(vector_index_no_deletions_skip_filter_check, true,
    "Whether to skip filter check during vector index search if table does not have "
    "updates/deletions. When false, the search reads the row of every candidate whose ybctid comes "
    "from its payload, also for an index which decides candidates by its vector deletions.");

DECLARE_bool(enable_colocated_table_tombstone_cache);
DECLARE_bool(vector_index_dump_stats);

namespace yb::docdb {

bool TEST_vector_index_filter_allowed = true;
size_t TEST_vector_index_max_checked_entries = std::numeric_limits<size_t>::max();

YB_STRONGLY_TYPED_BOOL(RequestFilter);
YB_STRONGLY_TYPED_BOOL(CheckEveryRow);

bool IsIntentRow(const std::vector<std::string>& intent_keys, Slice key) {
  return std::binary_search(
      intent_keys.begin(), intent_keys.end(), key, [](Slice lhs, Slice rhs) { return lhs < rhs; });
}

// What a VectorDeletionChecker decided about a candidate without reading its row.
YB_DEFINE_ENUM(VectorCandidateDecision,
    // Visible at the read time.
    (kAccepted)
    // Deleted or replaced.
    (kRemoved)
    // Written after the read time.
    (kInvisible)
    // The row of the candidate decides.
    (kReadRow));

// Tells the deleted and replaced vectors among the candidates of a vector index search. How it does
// depends on the index, see CreateVectorDeletionChecker.
class VectorDeletionChecker {
 public:
  virtual ~VectorDeletionChecker() = default;

  // Whether the search has vectors to reject even without a filter of its own or intent rows.
  virtual bool HasDeletions() const = 0;

  // Prepares the checks of the candidates, once the search is known to need them.
  virtual Status Start() {
    return Status::OK();
  }

  // Returns the ybctid of the row of the candidate, empty when the vector is removed.
  virtual Result<Slice> Resolve(const vector_index::VectorId& vector_id, Slice payload) = 0;

  // Decides the candidate last resolved, whose row has no intents.
  virtual Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, Slice ybctid) = 0;

  virtual bool UsesReverseMapping() const {
    return false;
  }

  // The reader DocVectorIndex::Search resolves the ybctids of the found vectors with, null when the
  // index stores payloads. Created also when the search does not filter its candidates.
  virtual Result<DocVectorIndexReverseMappingReader*> SearchReverseMappingReader() {
    return nullptr;
  }

  virtual Result<ReadRestartData> GetReadRestartData() const {
    return ReadRestartData();
  }
};

namespace {

// An index without payloads resolves its candidates through the reverse mapping. That also proves
// the row exists and still references the vector, since the entry is tombstoned when the row is
// deleted or its vector is replaced.
class ReverseMappingChecker : public VectorDeletionChecker {
 public:
  ReverseMappingChecker(const PgsqlReadOperationData& data, RequestFilter request_filter)
      : data_(data), request_filter_(request_filter) {
  }

  bool HasDeletions() const override {
    return data_.table_has_vector_deletion;
  }

  Status Start() override {
    return ResultToStatus(SearchReverseMappingReader());
  }

  Result<Slice> Resolve(const vector_index::VectorId& vector_id, Slice payload) override {
    // Missing entry or tombstone means the vector was removed.
    return reader_->FetchYbctid(vector_id);
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, Slice ybctid) override {
    return request_filter_ ? VectorCandidateDecision::kReadRow : VectorCandidateDecision::kAccepted;
  }

  bool UsesReverseMapping() const override {
    return true;
  }

  // The reader the candidates are resolved with, so the search sees the same snapshot (avoids a
  // spurious "Vector not found" when a DELETE applies between the two reads).
  Result<DocVectorIndexReverseMappingReader*> SearchReverseMappingReader() override {
    if (!reader_) {
      reader_ = VERIFY_RESULT(data_.vector_index->context().CreateReverseMappingReader(
          data_.read_operation_data.read_time, data_.read_operation_data.statistics));
    }
    return reader_.get();
  }

  Result<ReadRestartData> GetReadRestartData() const override {
    return reader_ ? reader_->GetReadRestartData() : ReadRestartData();
  }

 private:
  const PgsqlReadOperationData& data_;
  const RequestFilter request_filter_;
  DocVectorIndexReverseMappingReaderPtr reader_;
};

// An index which stores payloads on a table which writes the reverse mapping, i.e. created with
// vector_index_store_payload on a table created without it, see VectorIndexStoresPayload. Only the
// indexes of tables which write no reverse mapping keep deletions, see
// VectorIndexesUpdater::DeleteVectors. The ybctid in the payload proves neither that the row exists
// nor that it still references the vector, so the rows are read once the tablet has vector
// deletions.
class PayloadChecker : public VectorDeletionChecker {
 public:
  PayloadChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter,
      CheckEveryRow check_every_row)
      : data_(data),
        read_rows_(data.table_has_vector_deletion || request_filter || check_every_row) {
  }

  bool HasDeletions() const override {
    return data_.table_has_vector_deletion;
  }

  Result<Slice> Resolve(const vector_index::VectorId& vector_id, Slice payload) override {
    return dockv::DocVectorIndexPayloadYbctid(payload);
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, Slice ybctid) override {
    return read_rows_ ? VectorCandidateDecision::kReadRow : VectorCandidateDecision::kAccepted;
  }

 private:
  const PgsqlReadOperationData& data_;
  const bool read_rows_;
};

// An index of a table which writes no reverse mapping decides its candidates by the write times in
// their payloads and by its deletions, and reads a row only when they cannot decide.
class DeletionsChecker : public VectorDeletionChecker {
 public:
  DeletionsChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter,
      CheckEveryRow check_every_row)
      : data_(data),
        request_filter_(request_filter),
        check_every_row_(check_every_row),
        read_time_(data.read_operation_data.read_time),
        colocated_(data.doc_read_context.schema().has_colocation_id()) {
    // Row reads do not use the cache while it is disabled, nor does Decide then.
    if (colocated_ && FLAGS_enable_colocated_table_tombstone_cache) {
      table_tombstone_time_ = data.doc_read_context.GetCachedTableTombstoneTime(read_time_.read);
    }
  }

  bool HasDeletions() const override {
    return data_.table_has_vector_deletion || colocated_;
  }

  Status Start() override {
    // After the intents are read: an applied deletion is in the index before its intents are
    // removed. Before the search: a compaction drops a deletion only together with its vector.
    deletions_ = data_.vector_index->DeletionsLookup();
    RSTATUS_DCHECK(
        deletions_, IllegalState, "No deletions in an index of a table without reverse mapping");
    return Status::OK();
  }

  Result<Slice> Resolve(const vector_index::VectorId& vector_id, Slice payload) override {
    auto content = VERIFY_RESULT(dockv::DecodeDocVectorIndexPayload(payload));
    write_time_ = content.write_time;
    return content.ybctid;
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, Slice ybctid) override {
    // A vector written before the write time was added to the payload has none. With the flag off
    // the row decides, which also covers the gaps listed below.
    if (!write_time_.is_valid() || check_every_row_) {
      return VectorCandidateDecision::kReadRow;
    }
    auto visible = Visible(write_time_.hybrid_time(), ybctid);
    if (visible != VectorCandidateDecision::kAccepted) {
      return visible;
    }
    // An in-place truncate of a colocated table (yb_enable_alter_table_rewrite off) writes a table
    // tombstone and no vector deletions, so the vectors written at or below its time are dead.
    // TODO(vector_index): a compaction drops the table tombstone of an in-place truncate, after
    // which the vectors of the truncated rows are accepted.
    if (colocated_) {
      if (!table_tombstone_time_) {
        // Not cached yet: the row read applies the tombstone, and fills the cache for later
        // searches.
        return VectorCandidateDecision::kReadRow;
      }
      // With write ids, as a row read compares them.
      if (table_tombstone_time_->is_valid() && write_time_ <= *table_tombstone_time_) {
        return VectorCandidateDecision::kRemoved;
      }
    }
    // TODO(#40776): on an xCluster target the deletions are at local hybrid times, while the rows
    // keep the hybrid times of the source.
    // TODO(vector_index): an upsert, or the backfill insert of an online schema change, overwrites
    // a row without reading it, so it deletes no vector.
    auto deletion_time = VERIFY_RESULT(deletions_->Find(vector_id));
    if (deletion_time) {
      switch (Visible(deletion_time, ybctid)) {
        case VectorCandidateDecision::kAccepted:
          return VectorCandidateDecision::kRemoved;
        case VectorCandidateDecision::kReadRow:
          return VectorCandidateDecision::kReadRow;
        case VectorCandidateDecision::kRemoved: [[fallthrough]];
        case VectorCandidateDecision::kInvisible:
          break;
      }
    }
    return request_filter_ ? VectorCandidateDecision::kReadRow : VectorCandidateDecision::kAccepted;
  }

  Result<ReadRestartData> GetReadRestartData() const override {
    return read_restart_data_;
  }

 private:
  // Whether a write at write_time is visible at the read time, kAccepted when it is. Requests a
  // read restart when write_time is in the uncertainty window, as a read of the row would. Returns
  // kReadRow above the local limit up to the global limit, where a read of the row restarts for a
  // transaction which wrote its intents at or below the local limit, while the payload has only
  // the commit time.
  VectorCandidateDecision Visible(HybridTime write_time, Slice ybctid) {
    if (write_time <= read_time_.read) {
      return VectorCandidateDecision::kAccepted;
    }
    if (write_time <= read_time_.local_limit) {
      read_restart_data_.MakeAtLeast(ReadRestartData {
        .restart_time = write_time,
        .key = KeyBuffer(ybctid),
      });
      return VectorCandidateDecision::kInvisible;
    }
    if (write_time <= read_time_.global_limit) {
      return VectorCandidateDecision::kReadRow;
    }
    return VectorCandidateDecision::kInvisible;
  }

  const PgsqlReadOperationData& data_;
  const RequestFilter request_filter_;
  // vector_index_no_deletions_skip_filter_check is off.
  const CheckEveryRow check_every_row_;
  const ReadHybridTime read_time_;
  const bool colocated_;
  // The table tombstone time at the read time of a colocated table, when it is cached.
  std::optional<DocHybridTime> table_tombstone_time_;
  std::optional<vector_index::VectorLSMDeletionsLookup> deletions_;
  // The write time of the candidate last resolved.
  DocHybridTime write_time_;
  ReadRestartData read_restart_data_;
};

// An index either stores a payload for all its vectors or for none of them, and every index of a
// table which writes no reverse mapping stores payloads, see DocVectorIndex::StoresPayload.
std::unique_ptr<VectorDeletionChecker> CreateVectorDeletionChecker(
    const PgsqlReadOperationData& data, RequestFilter request_filter,
    CheckEveryRow check_every_row) {
  const auto& index = *data.vector_index;
  if (!index.StoresPayload()) {
    return std::make_unique<ReverseMappingChecker>(data, request_filter);
  }
  if (index.HasReverseMapping()) {
    return std::make_unique<PayloadChecker>(data, request_filter, check_every_row);
  }
  return std::make_unique<DeletionsChecker>(data, request_filter, check_every_row);
}

} // namespace

PgsqlVectorFilter::PgsqlVectorFilter(
    std::reference_wrapper<const docdb::DocVectorIndexMetrics> metrics,
    const std::vector<std::string>& intent_keys)
    : metrics_(metrics), iter_(&iter_holder_), intent_keys_(intent_keys) {
}

PgsqlVectorFilter::~PgsqlVectorFilter() {
  if (active_) {
    metrics_.filter_checked->Increment(num_checked_entries_);
    metrics_.filter_accepted->Increment(num_accepted_entries_);
    metrics_.filter_removed->Increment(num_removed_);
    metrics_.filter_read_rows->Increment(num_read_rows_);
    LOG_IF(INFO, FLAGS_vector_index_dump_stats)
        << "VI_STATS: PgsqlVectorFilter, checked: " << num_checked_entries_ << ", accepted: "
        << num_accepted_entries_ << ", num removed: " << num_removed_
        << ", read rows: " << num_read_rows_
        << (row_ && iter_.has_filter() ? Format(", found: $0", num_found_entries_) : "");
  }
  DCHECK_LE(num_checked_entries_, TEST_vector_index_max_checked_entries);
}

Result<bool> PgsqlVectorFilter::Init(const PgsqlReadOperationData& data) {
  data_ = &data;
  const RequestFilter request_filter(FilteringIterator::NeedFilter(data.request));
  // Read once: a search that skipped InitRowRead must not stop deciding by times.
  const CheckEveryRow check_every_row(!FLAGS_vector_index_no_deletions_skip_filter_check);
  // Also for an inactive filter, see SearchReverseMappingReader.
  checker_ = CreateVectorDeletionChecker(data, request_filter, check_every_row);
  if (FLAGS_vector_index_skip_filter_check) {
    return false;
  }
  auto check_rows = request_filter || check_every_row;
  if (!check_rows && intent_keys_.empty() && !checker_->HasDeletions()) {
    LOG_IF(INFO, FLAGS_vector_index_dump_stats)
        << "VI_STATS: PgsqlVectorFilter, "
           "skip because filter not specified and table does not have deletions";
    return false;
  }
  RETURN_NOT_OK(checker_->Start());
  active_ = true;
  if (check_rows) {
    RETURN_NOT_OK(InitRowRead());
  }
  return true;
}

bool PgsqlVectorFilter::operator()(const vector_index::VectorId& vector_id, Slice payload) {
  if (!active_) {
    return true;
  }
  if (!status_.ok()) {
    return false;
  }
  ++num_checked_entries_;

  auto ybctid_result = checker_->Resolve(vector_id, payload);
  if (!ybctid_result.ok()) {
    status_ = std::move(ybctid_result.status());
    return false;
  }
  auto ybctid = *ybctid_result;
  if (ybctid.empty()) {
    ++num_removed_;
    return false;
  }
  // Such a row is added at its current version, see VectorIndexKeyProvider::Prefetch.
  if (IsIntentRow(intent_keys_, ybctid)) {
    return false;
  }
  auto decision = Decide(vector_id, ybctid);
  if (decision) {
    return *decision;
  }
  if (!row_) {
    status_ = InitRowRead();
    if (!status_.ok()) {
      return false;
    }
  }
  if (need_refresh_) {
    iter_.Refresh();
  }
  ++num_read_rows_;
  auto fetch_result = iter_.FetchTuple(ybctid, &*row_, BoundToTuple::kTrue);
  if (!fetch_result.ok()) {
    status_ = std::move(fetch_result.status());
    return false;
  }
  // TODO(vector_index) Actually we already have all necessary info to generate response,
  // but we don't know whether this row will be in top or not.
  // So need to extend usearch interface to also provide us ability to store fetched row.

  need_refresh_ = *fetch_result == FetchResult::NotFound;
  if (*fetch_result != FetchResult::Found) {
    if (*fetch_result == FetchResult::NotFound) {
      // The row is gone, so the vector belongs to a deleted row.
      ++num_removed_;
    }
    return false;
  }
  ++num_found_entries_;
  auto vector_value = row_->GetValueByIndex(index_column_index_);
  if (!vector_value) {
    return false;
  }
  auto encoded_value = dockv::EncodedDocVectorValue::FromSlice(vector_value->binary_value());
  if (vector_id.AsSlice() != encoded_value.id) {
    // The row no longer references this vector, i.e. the vector was replaced by an update.
    // Such a vector is filtered out above when the reverse mapping is used, unless the update
    // is in the uncertainty window: the row then reads at a later version than the read time,
    // e.g. from the intents of a transaction committed after ReadIntentRowKeys. The read is
    // restarted in that case, otherwise the reverse mapping and the row disagree.
    if (checker_->UsesReverseMapping()) {
      auto read_restart_data = GetReadRestartData();
      if (!read_restart_data.ok()) {
        status_ = std::move(read_restart_data.status());
        return false;
      }
      LOG_IF(DFATAL, !read_restart_data->is_valid())
          << "Referenced row with wrong vector id: " << encoded_value.DecodeId()
          << ", expected: " << vector_id;
    }
    ++num_removed_;
    return false;
  }
  ++num_accepted_entries_;
  return true;
}

std::optional<bool> PgsqlVectorFilter::Decide(
    const vector_index::VectorId& vector_id, Slice ybctid) {
  auto decision = checker_->Decide(vector_id, ybctid);
  if (!decision.ok()) {
    status_ = std::move(decision.status());
    return false;
  }
  switch (*decision) {
    case VectorCandidateDecision::kAccepted:
      ++num_accepted_entries_;
      return true;
    case VectorCandidateDecision::kRemoved:
      ++num_removed_;
      return false;
    case VectorCandidateDecision::kInvisible:
      return false;
    case VectorCandidateDecision::kReadRow:
      return std::nullopt;
  }
  FATAL_INVALID_ENUM_VALUE(VectorCandidateDecision, *decision);
}

Result<DocVectorIndexReverseMappingReader*> PgsqlVectorFilter::SearchReverseMappingReader() {
  return checker_->SearchReverseMappingReader();
}

Result<ReadRestartData> PgsqlVectorFilter::GetReadRestartData() const {
  ReadRestartData result;
  if (iter_holder_) {
    result = VERIFY_RESULT(iter_holder_->GetReadRestartData());
  }
  result.MakeAtLeast(VERIFY_RESULT(checker_->GetReadRestartData()));
  return result;
}

Status PgsqlVectorFilter::InitRowRead() {
  CHECK(TEST_vector_index_filter_allowed);
  const auto& data = *data_;
  std::vector<ColumnId> columns;
  ColumnId index_column = data.vector_index->column_id();
  for (const auto& col_ref : data.request.col_refs()) {
    if (col_ref.column_id() == index_column) {
      index_column_index_ = columns.size();
    }
    columns.push_back(ColumnId(col_ref.column_id()));
  }
  if (index_column_index_ == std::numeric_limits<size_t>::max()) {
    index_column_index_ = columns.size();
    columns.push_back(index_column);
  }
  projection_.Init(data.doc_read_context.schema(), columns);
  row_.emplace(projection_);
  return iter_.InitForYbctid(data, projection_, data.doc_read_context, {});
}

} // namespace yb::docdb
