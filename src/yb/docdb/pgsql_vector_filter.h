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

#include "yb/util/slice.h"
#include "yb/util/status.h"

namespace yb::docdb {

class VectorDeletionChecker;

// Whether key is among intent_keys, see ReadIntentRowKeys.
bool IsIntentRow(const std::vector<std::string>& intent_keys, Slice key);

// Decides which candidates of a vector index search are visible at the read time of the request.
class PgsqlVectorFilter {
 public:
  PgsqlVectorFilter(
      std::reference_wrapper<const docdb::DocVectorIndexMetrics> metrics,
      const std::vector<std::string>& intent_keys);

  ~PgsqlVectorFilter();

  Result<bool> Init(const PgsqlReadOperationData& data);

  bool operator()(const vector_index::VectorId& vector_id, Slice payload);

  const Status& status() const {
    return status_;
  }

  // The reader DocVectorIndex::Search resolves the ybctids of the found vectors with, null when the
  // index stores payloads. The filter resolves its candidates with the same reader.
  Result<DocVectorIndexReverseMappingReader*> SearchReverseMappingReader();

  // The rows and reverse mapping entries the filter and the search read decide which vectors are
  // search results, so the read has to be restarted when they are in the uncertainty window, even
  // though ExecuteBatchKeys does not fetch the rows of the vectors left out.
  Result<ReadRestartData> GetReadRestartData() const;

 private:
  Status InitRowRead();

  // Decides the candidate, whose row has no intents, without reading its row. Returns nullopt
  // when the row has to be read.
  std::optional<bool> Decide(const vector_index::VectorId& vector_id, Slice ybctid);

  const docdb::DocVectorIndexMetrics& metrics_;
  // Set by Init, outlives the search.
  const PgsqlReadOperationData* data_ = nullptr;
  // Not table_iter_ of the read operation: ExecuteBatchKeys replaces that one, discarding its read
  // restart data.
  YQLRowwiseIteratorIf::UniPtr iter_holder_;
  FilteringIterator iter_;
  // Keys of the rows with intents, in key order.
  const std::vector<std::string>& intent_keys_;
  dockv::ReaderProjection projection_;
  // Set by Init.
  std::unique_ptr<VectorDeletionChecker> checker_;
  // Init decided that the search needs the filter.
  bool active_ = false;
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
