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
#include <memory>
#include <optional>

#include "yb/common/common_fwd.h"

#include "yb/docdb/doc_pg_expr.h"
#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/ql_rowwise_iterator_interface.h"
#include "yb/docdb/ql_storage_interface.h"

#include "yb/dockv/dockv_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/result.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::docdb {

YB_DEFINE_ENUM(FetchResult, (NotFound)(FilteredOut)(Found));

// Whether a tuple fetch is bounded to the tuple, see FilteringIterator::FetchTuple.
YB_STRONGLY_TYPED_BOOL(BoundToTuple);

Result<YQLRowwiseIteratorIf::UniPtr> CreateIterator(
    const PgsqlReadOperationData& data,
    const PgsqlReadRequestMsg& request,
    const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> doc_read_context,
    SkipSeek skip_seek = SkipSeek::kFalse);

Result<std::unique_ptr<YQLRowwiseIteratorIf>> CreateYbctidIterator(
    const PgsqlReadOperationData& data, const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> read_context, const YbctidBounds& bounds,
    SkipSeek skip_seek);

class FilteringIterator {
 public:
  explicit FilteringIterator(std::unique_ptr<YQLRowwiseIteratorIf>* iterator_holder)
      : iterator_holder_(*iterator_holder) {}

  Status Init(
      const PgsqlReadOperationData& data,
      const PgsqlReadRequestMsg& request,
      const dockv::ReaderProjection& projection,
      std::reference_wrapper<const DocReadContext> read_context);

  Status InitForYbctid(
      const PgsqlReadOperationData& data,
      const dockv::ReaderProjection& projection,
      std::reference_wrapper<const DocReadContext> read_context,
      const YbctidBounds& bounds);

  void Refresh();

  Result<FetchResult> FetchNext(dockv::PgTableRow* table_row);

  Result<bool> FetchNextMatch(dockv::PgTableRow* table_row);

  // A vector search or a batch of keys can ask for a tuple the read does not see, and a fetch of
  // such a tuple would step over the entries past it that the read does not see either, e.g.
  // deleted or written after the read time. The bound stops it at the tuple. An index scan looks
  // up tuples that the index yields for the same read, so it keeps the unbounded seek.
  Result<FetchResult> FetchTuple(
      Slice tuple_id, dockv::PgTableRow* row, BoundToTuple bound_to_tuple);

  YQLRowwiseIteratorIf& impl() const {
    return *iterator_holder_;
  }

  bool has_filter() const {
    DCHECK(iterator_holder_ != nullptr);
    return filter_.has_value();
  }

  static bool NeedFilter(const PgsqlReadRequestMsg& request);

  // Returns the executor of the WHERE clauses of a request that has them, see NeedFilter, over rows
  // with the specified projection.
  static Result<DocPgExprExecutor> CreateFilter(
      const PgsqlReadRequestMsg& request, const Schema& schema,
      const dockv::ReaderProjection& projection);

 private:
  Status InitCommon(
      const PgsqlReadRequestMsg& request, const Schema& schema,
      const dockv::ReaderProjection& projection);

  Result<bool> MatchFilter(const dockv::PgTableRow& row);

  Result<FetchResult> CheckFilter(const dockv::PgTableRow& row);

  std::unique_ptr<YQLRowwiseIteratorIf>& iterator_holder_;
  std::optional<DocPgExprExecutor> filter_;
};

} // namespace yb::docdb
