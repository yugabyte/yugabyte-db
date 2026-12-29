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
#include "yb/dockv/pg_key_decoder.h"

#include "yb/util/enums.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/status_format.h"

#include "yb/vector_index/vector_lsm_deletions.h"

DEFINE_RUNTIME_bool(vector_index_skip_filter_check, false,
    "Whether to skip the filter checks of vector index searches and compactions. Made to "
    "measure pure vector index search performance. Not for production unless the table has no "
    "vector deletions, updates, truncates or search filters.");

DEFINE_RUNTIME_bool(vector_index_no_deletions_skip_filter_check, true,
    "Whether to skip filter check during vector index search if table does not have "
    "updates/deletions. When false, the search reads the row of every candidate whose ybctid comes "
    "from its payload, also for an index which decides candidates by its vector deletions, unless "
    "vector_index_check_filter_by_key already rejects the candidate. The vectors deleted by an "
    "in-place truncate of a colocated table are skipped without it.");

DEFINE_RUNTIME_bool(vector_index_check_filter_by_key, true,
    "Whether a vector index search checks a filter that uses only primary key columns against the "
    "keys of the candidates, without reading their rows.");

DECLARE_bool(vector_index_dump_stats);

namespace yb::docdb {

bool TEST_vector_index_filter_allowed = true;
size_t TEST_vector_index_max_checked_entries = std::numeric_limits<size_t>::max();
uint64_t TEST_vector_index_filter_check_delay_ms = 0;

namespace {

// What a CandidateChecker decided about a candidate without reading its row.
YB_DEFINE_ENUM(VectorCandidateDecision,
    (kAccepted)   // Visible at the read time.
    (kRemoved)    // Deleted or replaced.
    (kInvisible)  // Written after the read time.
    (kReadRow));  // The row of the candidate decides.

} // namespace

struct PgsqlVectorFilter::ResolvedCandidate {
  // Empty when the vector is removed.
  Slice ybctid;
  // Invalid when the index does not keep it.
  DocHybridTime write_time;
  // The time of the reverse mapping entry, when the candidate is resolved through it. Valid until
  // the next fetch of the reader.
  EncodedDocHybridTimeRef reverse_mapping_write_time;

  ResolvedCandidate(Slice ybctid_, DocHybridTime write_time_)
      : ybctid(ybctid_), write_time(write_time_) {}

  explicit ResolvedCandidate(const dockv::DocVectorIndexPayloadContent& content)
      : ResolvedCandidate(content.ybctid, content.write_time) {}

  // For an entry with the ybctid as its value, see FetchYbctidEntry.
  explicit ResolvedCandidate(const DocVectorIndexReverseMappingEntry& entry)
      : ybctid(entry.value), write_time(DocHybridTime::kInvalid),
        reverse_mapping_write_time(entry.write_time) {}
};

// Checks the filter of a request that uses only key columns against the ybctid of a candidate. The
// key of a row never changes, so a mismatch rejects the candidate whatever its row is.
class PgsqlVectorFilter::KeyFilter {
 public:
  // Returns null when the filter of the request needs the row.
  static Result<std::unique_ptr<KeyFilter>> Create(const PgsqlReadOperationData& data) {
    if (!FLAGS_vector_index_check_filter_by_key || !FilteringIterator::NeedFilter(data.request)) {
      return nullptr;
    }
    const auto& schema = data.doc_read_context.schema();
    std::vector<ColumnId> columns;
    for (const auto& col_ref : data.request.col_refs()) {
      // Only the columns of expressions carry a type, see DocPgExprExecutorBuilder.
      if (!col_ref.has_typid()) {
        continue;
      }
      ColumnId column_id(col_ref.column_id());
      if (!schema.is_key_column(column_id)) {
        return nullptr;
      }
      columns.push_back(column_id);
    }
    if (columns.empty()) {
      return nullptr;
    }
    auto result = std::make_unique<KeyFilter>(data.doc_read_context, columns);
    result->filter_.emplace(VERIFY_RESULT(FilteringIterator::CreateFilter(
        data.request, schema, result->projection_)));
    return result;
  }

  KeyFilter(const DocReadContext& doc_read_context, const std::vector<ColumnId>& columns)
      : projection_(doc_read_context.schema(), columns),
        decoder_(doc_read_context.schema(), projection_),
        hash_code_size_(
            doc_read_context.key_prefix_encoded_len() -
            doc_read_context.table_key_prefix().size()),
        row_(projection_) {
  }

  Result<bool> Matches(Slice ybctid) {
    row_.Reset();
    RETURN_NOT_OK(decoder_.Decode(ybctid.WithoutPrefix(hash_code_size_), &row_));
    return filter_->Exec(row_);
  }

 private:
  const dockv::ReaderProjection projection_;
  const dockv::PgKeyDecoder decoder_;
  // A ybctid has no table key prefix, but has the hash code, which the decoder does not expect.
  const size_t hash_code_size_;
  dockv::PgTableRow row_;
  std::optional<DocPgExprExecutor> filter_;
};

// Decides which candidates of a vector index search are results: finds the row of a candidate and
// rejects the deleted, replaced and not yet visible vectors. How depends on the index, see
// CreateCandidateChecker.
class PgsqlVectorFilter::CandidateChecker {
 public:
  explicit CandidateChecker(DocHybridTime truncate_time)
      : truncate_(truncate_time) {
  }

  virtual ~CandidateChecker() = default;

  // Whether the candidates have to be checked even when the request has no WHERE clause and no rows
  // have intents, e.g. because the tablet has vector deletions.
  virtual bool NeedsCheck() const = 0;

  // Called once the search is known to check its candidates.
  virtual Status Init() {
    return Status::OK();
  }

  virtual Result<ResolvedCandidate> Resolve(
      const vector_index::VectorId& vector_id, Slice payload) = 0;

  // Whether the resolved candidate is a search result, see VectorCandidateDecision. Called only for
  // the rows without intents.
  virtual Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, const ResolvedCandidate& candidate) = 0;

  virtual bool UsesReverseMapping() const = 0;

  // See PgsqlVectorFilter::GetReverseMappingReader. Also used when the filter is inactive.
  virtual Result<DocVectorIndexReverseMappingReader*> GetReverseMappingReader() {
    return nullptr;
  }

  virtual Result<ReadRestartData> GetReadRestartData() const {
    return ReadRestartData{};
  }

 protected:
  // The latest in-place truncate visible at the read time.
  const VectorIndexTruncate truncate_;
};

// An index without payloads resolves its candidates through the reverse mapping. That also proves
// the row exists and still references the vector, since the entry is tombstoned when the row is
// deleted or its vector is replaced.
class PgsqlVectorFilter::ReverseMappingOnlyChecker : public CandidateChecker {
 public:
  ReverseMappingOnlyChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter, DocHybridTime truncate_time)
      : CandidateChecker(truncate_time), data_(data), request_filter_(request_filter) {
  }

  bool NeedsCheck() const override {
    return data_.table_has_vector_deletion || truncate_;
  }

  Status Init() override {
    // So Resolve can use it unchecked. DocVectorIndex::Search gets the same reader, so a DELETE
    // applied between the two reads cannot fail the search with "Vector not found".
    return ResultToStatus(GetReverseMappingReader());
  }

  Result<ResolvedCandidate> Resolve(
      const vector_index::VectorId& vector_id, Slice payload) override {
    // Missing entry or tombstone means the vector was removed.
    return ResolvedCandidate(VERIFY_RESULT(reader_->FetchYbctidEntry(vector_id)));
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, const ResolvedCandidate& candidate) override {
    // Before a row read: the row of a truncated vector can be inserted again, with another vector.
    if (truncate_.Deletes(candidate.reverse_mapping_write_time)) {
      return VectorCandidateDecision::kRemoved;
    }
    return request_filter_ ? VectorCandidateDecision::kReadRow : VectorCandidateDecision::kAccepted;
  }

  bool UsesReverseMapping() const override {
    return true;
  }

  Result<DocVectorIndexReverseMappingReader*> GetReverseMappingReader() override {
    if (!reader_) {
      reader_ = VERIFY_RESULT(data_.vector_index->context().CreateReverseMappingReader(
          data_.read_operation_data.read_time, data_.read_operation_data.statistics));
    }
    return reader_.get();
  }

  Result<ReadRestartData> GetReadRestartData() const override {
    return reader_ ? reader_->GetReadRestartData() : ReadRestartData{};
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
class PgsqlVectorFilter::HybridChecker : public CandidateChecker {
 public:
  HybridChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter,
      CheckEveryRow check_every_row, DocHybridTime truncate_time)
      : CandidateChecker(truncate_time),
        data_(data),
        read_rows_(data.table_has_vector_deletion || request_filter || check_every_row) {
  }

  bool NeedsCheck() const override {
    return data_.table_has_vector_deletion || truncate_;
  }

  bool UsesReverseMapping() const override {
    return false;
  }

  Result<ResolvedCandidate> Resolve(
      const vector_index::VectorId& vector_id, Slice payload) override {
    if (!truncate_) {
      return ResolvedCandidate(
          VERIFY_RESULT(dockv::DocVectorIndexPayloadYbctid(payload)), DocHybridTime::kInvalid);
    }
    return ResolvedCandidate(VERIFY_RESULT(dockv::DecodeDocVectorIndexPayload(payload)));
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, const ResolvedCandidate& candidate) override {
    if (truncate_) {
      // Without a write time the row decides: it no longer references a truncated vector.
      if (!candidate.write_time.is_valid()) {
        return VectorCandidateDecision::kReadRow;
      }
      if (truncate_.Deletes(candidate.write_time)) {
        return VectorCandidateDecision::kRemoved;
      }
    }
    return read_rows_ ? VectorCandidateDecision::kReadRow : VectorCandidateDecision::kAccepted;
  }

 private:
  const PgsqlReadOperationData& data_;
  const bool read_rows_;
};

// An index of a table which writes no reverse mapping decides its candidates by the write times in
// their payloads and by its deletions, and reads a row only when they cannot decide.
class PgsqlVectorFilter::PayloadOnlyChecker : public CandidateChecker {
 public:
  PayloadOnlyChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter,
      CheckEveryRow check_every_row, DocHybridTime truncate_time)
      : CandidateChecker(truncate_time),
        data_(data),
        request_filter_(request_filter),
        check_every_row_(check_every_row),
        read_time_(data.read_operation_data.read_time) {
  }

  bool NeedsCheck() const override {
    return data_.table_has_vector_deletion || truncate_;
  }

  bool UsesReverseMapping() const override {
    return false;
  }

  Status Init() override {
    // After the intents are read: an applied deletion is in the index before its intents are
    // removed. Before the search: a compaction drops a deletion only together with its vector.
    deletions_ = data_.vector_index->DeletionsLookup();
    RSTATUS_DCHECK(
        deletions_, IllegalState, "No deletions in an index of a table without reverse mapping");
    return Status::OK();
  }

  Result<ResolvedCandidate> Resolve(
      const vector_index::VectorId& vector_id, Slice payload) override {
    return ResolvedCandidate(VERIFY_RESULT(dockv::DecodeDocVectorIndexPayload(payload)));
  }

  Result<VectorCandidateDecision> Decide(
      const vector_index::VectorId& vector_id, const ResolvedCandidate& candidate) override {
    const auto& write_time = candidate.write_time;
    // The truncate is visible at the read time, and so is every vector it deletes.
    if (truncate_.Deletes(write_time)) {
      return VectorCandidateDecision::kRemoved;
    }
    // A vector written before the write time was added to the payload has none. With the flag off
    // the row decides, which also covers the gaps listed below.
    if (!write_time.is_valid() || check_every_row_) {
      return VectorCandidateDecision::kReadRow;
    }
    auto visible = Visible(write_time.hybrid_time(), candidate.ybctid);
    if (visible != VectorCandidateDecision::kAccepted) {
      return visible;
    }
    // TODO(#40776): on an xCluster target the deletions are at local hybrid times, while the rows
    // keep the hybrid times of the source.
    // TODO(vector_index): the backfill insert of an online schema change overwrites a row without
    // reading it, so it deletes no vector. An upsert does too, but is refused on a table with an
    // index, except for #37994.
    auto deletion_time = VERIFY_RESULT(deletions_->Find(vector_id));
    if (deletion_time) {
      switch (Visible(deletion_time, candidate.ybctid)) {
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
  const CheckEveryRow check_every_row_;
  const ReadHybridTime read_time_;
  std::optional<vector_index::VectorLSMDeletionsLookup> deletions_;
  ReadRestartData read_restart_data_;
};

// An index either stores a payload for all its vectors or for none of them, and every index of a
// table which writes no reverse mapping stores payloads, see DocVectorIndex::StoresPayload.
std::unique_ptr<PgsqlVectorFilter::CandidateChecker> PgsqlVectorFilter::CreateCandidateChecker(
    const PgsqlReadOperationData& data, RequestFilter request_filter,
    CheckEveryRow check_every_row, DocHybridTime truncate_time) {
  const auto& index = *data.vector_index;
  if (!index.StoresPayload()) {
    return std::make_unique<ReverseMappingOnlyChecker>(data, request_filter, truncate_time);
  }
  if (index.HasReverseMapping()) {
    return std::make_unique<HybridChecker>(data, request_filter, check_every_row, truncate_time);
  }
  return std::make_unique<PayloadOnlyChecker>(
      data, request_filter, check_every_row, truncate_time);
}

PgsqlVectorFilter::PgsqlVectorFilter(
    std::reference_wrapper<const docdb::DocVectorIndexMetrics> metrics,
    const IntentRowKeys& intent_keys)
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
  stop_search_ = StopScanTime(data.read_operation_data);
  const auto need_filter = FilteringIterator::NeedFilter(data.request);
  key_filter_ = VERIFY_RESULT(KeyFilter::Create(data));
  const RequestFilter request_filter(need_filter && !key_filter_);
  // Read once, so this and the checker agree on it for the whole search.
  const CheckEveryRow check_every_row(!FLAGS_vector_index_no_deletions_skip_filter_check);
  // An in-place truncate of a colocated table deletes the vectors written at or below its table
  // tombstone, see DocVectorIndexContext::IndexedTableTombstoneTime.
  const auto truncate_time = VERIFY_RESULT(data.ql_storage.GetTableTombstoneTime(
      data.doc_read_context, data.txn_op_context, data.read_operation_data));
  // Also for an inactive filter, see GetReverseMappingReader.
  checker_ = CreateCandidateChecker(data, request_filter, check_every_row, truncate_time);
  if (FLAGS_vector_index_skip_filter_check) {
    return false;
  }
  auto check_rows = request_filter || check_every_row;
  if (!need_filter && !check_rows && intent_keys_.empty() && !checker_->NeedsCheck()) {
    LOG_IF(INFO, FLAGS_vector_index_dump_stats)
        << "VI_STATS: PgsqlVectorFilter, "
           "skip because filter not specified and table does not have deletions";
    return false;
  }
  RETURN_NOT_OK(checker_->Init());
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
  if (PREDICT_FALSE(TEST_vector_index_filter_check_delay_ms)) {
    SleepFor(MonoDelta::FromMilliseconds(TEST_vector_index_filter_check_delay_ms));
  }
  if (CoarseMonoClock::now() >= stop_search_) {
    status_ = STATUS_FORMAT(
        TimedOut, "Vector index search exceeded deadline after checking $0 vectors",
        num_checked_entries_);
    return false;
  }
  ++num_checked_entries_;

  auto candidate = checker_->Resolve(vector_id, payload);
  if (!candidate.ok()) {
    status_ = std::move(candidate.status());
    return false;
  }
  auto ybctid = candidate->ybctid;
  if (ybctid.empty()) {
    ++num_removed_;
    return false;
  }
  // Such a row is added at its current version, see VectorIndexKeyProvider::Prefetch.
  if (std::ranges::binary_search(intent_keys_, ybctid.AsStringView())) {
    return false;
  }
  // The filter could fail on a row which is deleted or not visible, e.g. divide by zero. So its
  // error is reported only if the checker accepts the candidate.
  Status key_filter_status;
  if (key_filter_) {
    auto matches = key_filter_->Matches(ybctid);
    if (!matches.ok()) {
      key_filter_status = std::move(matches.status());
    } else if (!*matches) {
      return false;
    }
  }
  auto decision = checker_->Decide(vector_id, *candidate);
  if (!decision.ok()) {
    status_ = std::move(decision.status());
    return false;
  }
  switch (*decision) {
    case VectorCandidateDecision::kAccepted:
      if (!key_filter_status.ok()) {
        status_ = std::move(key_filter_status);
        return false;
      }
      ++num_accepted_entries_;
      return true;
    case VectorCandidateDecision::kRemoved:
      ++num_removed_;
      return false;
    case VectorCandidateDecision::kInvisible:
      return false;
    case VectorCandidateDecision::kReadRow:
      // Reading the row checks the filter again and reports its error.
      break;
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

Result<DocVectorIndexReverseMappingReader*> PgsqlVectorFilter::GetReverseMappingReader() {
  return checker_->GetReverseMappingReader();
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
