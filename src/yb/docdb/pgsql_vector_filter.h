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

#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "yb/common/hybrid_time.h"

#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/pgsql_filtering_iterator.h"

#include "yb/dockv/pg_row.h"
#include "yb/dockv/reader_projection.h"

#include "yb/util/monotime.h"
#include "yb/util/slice.h"
#include "yb/util/status.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::docdb {

// Decides which candidates of a vector index search are visible at the read time of the request.
class PgsqlVectorFilter {
 public:
  PgsqlVectorFilter(
      std::reference_wrapper<const docdb::DocVectorIndexMetrics> metrics,
      const IntentRowKeys& intent_keys);

  ~PgsqlVectorFilter();

  // Returns whether the search has to filter its candidates.
  Result<bool> Init(const PgsqlReadOperationData& data);

  bool operator()(const vector_index::VectorId& vector_id, Slice payload);

  const Status& status() const {
    return status_;
  }

  // Returns the reader that DocVectorIndex::Search uses to resolve the ybctids of the found
  // vectors, or null when the index stores payloads. The filter resolves its candidates with the
  // same reader, so both see the same snapshot.
  Result<DocVectorIndexReverseMappingReader*> GetReverseMappingReader();

  // The read restart data of everything the filter read to decide the candidates.
  Result<ReadRestartData> GetReadRestartData() const;

 private:
  // The request has a filter of its own, e.g. a WHERE clause pushed down to DocDB, that KeyFilter
  // cannot check, so only the row of a candidate can tell whether it is a search result.
  YB_STRONGLY_TYPED_BOOL(RequestFilter);
  // Read the row of every candidate that KeyFilter does not reject, i.e.
  // vector_index_no_deletions_skip_filter_check is off.
  YB_STRONGLY_TYPED_BOOL(CheckEveryRow);

  class CandidateChecker;
  class HybridChecker;
  class KeyFilter;
  class PayloadOnlyChecker;
  class ReverseMappingOnlyChecker;
  struct ResolvedCandidate;

  Status InitRowRead();

  static std::unique_ptr<CandidateChecker> CreateCandidateChecker(
      const PgsqlReadOperationData& data, RequestFilter request_filter,
      CheckEveryRow check_every_row, DocHybridTime truncate_time);

  const docdb::DocVectorIndexMetrics& metrics_;

  // Set by Init, outlives the search.
  const PgsqlReadOperationData* data_ = nullptr;

  // Not table_iter_ of the read operation: ExecuteBatchKeys replaces that one, discarding its read
  // restart data.
  YQLRowwiseIteratorIf::UniPtr iter_holder_;

  FilteringIterator iter_;
  const IntentRowKeys& intent_keys_;
  dockv::ReaderProjection projection_;
  // Set by Init.
  std::unique_ptr<CandidateChecker> checker_;
  // Set by Init when the filter of the request uses only key columns. Then the checker does not
  // read rows for it.
  std::unique_ptr<KeyFilter> key_filter_;

  // Init decided that the search needs the filter.
  bool active_ = false;

  // After this time, the filter fails the search with TimedOut.
  CoarseTimePoint stop_search_ = CoarseTimePoint::max();

  Status status_;
  size_t index_column_index_ = std::numeric_limits<size_t>::max();
  std::optional<dockv::PgTableRow> row_;
  bool need_refresh_ = false;
  size_t num_read_rows_ = 0;
  size_t num_checked_entries_ = 0;
  size_t num_found_entries_ = 0;
  size_t num_accepted_entries_ = 0;
  size_t num_removed_ = 0;
};

} // namespace yb::docdb
