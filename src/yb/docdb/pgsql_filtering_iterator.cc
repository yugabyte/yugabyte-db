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

#include "yb/docdb/pgsql_filtering_iterator.h"

#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/pgsql_protocol.pb.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/doc_rowwise_iterator.h"
#include "yb/docdb/pgsql_operation.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/pg_row.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/strings/escaping.h"

#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"

namespace yb::docdb {

Result<YQLRowwiseIteratorIf::UniPtr> CreateIterator(
    const PgsqlReadOperationData& data,
    const PgsqlReadRequestMsg& request,
    const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> doc_read_context,
    SkipSeek skip_seek) {
  VLOG_IF(2, request.is_for_backfill()) << "Creating iterator for " << AsString(request);

  YQLRowwiseIteratorIf::UniPtr result;
  // TODO(neil) Remove the following IF block when it is completely obsolete.
  // The following IF block gets used in the CREATE INDEX codepath.
  if (request.has_ybctid_column_value()) {
    Slice value = request.ybctid_column_value().value().binary_value();
    result = VERIFY_RESULT(data.ql_storage.GetIteratorForYbctid(
        request.stmt_id(), projection, doc_read_context, data.txn_op_context,
        data.read_operation_data, {value, value}, data.pending_op));
  } else {
    dockv::SubDocKey start_sub_doc_key;
    auto actual_read_time = data.read_operation_data.read_time;
    // Decode the start SubDocKey from the paging state and set scan start key.
    if (request.has_paging_state() &&
        request.paging_state().has_next_row_key() &&
        !request.paging_state().next_row_key().empty()) {
      dockv::KeyBytes start_key_bytes(request.paging_state().next_row_key());
      RETURN_NOT_OK(start_sub_doc_key.FullyDecodeFrom(start_key_bytes.AsSlice()));
      // TODO(dmitry) Remove backward compatibility block when obsolete.
      if (!data.is_explicit_request_read_time) {
        if (request.paging_state().has_read_time()) {
          actual_read_time = ReadHybridTime::FromPB(request.paging_state().read_time());
        } else {
          actual_read_time.read = start_sub_doc_key.hybrid_time();
        }
      }
    } else if (request.is_for_backfill()) {
      RSTATUS_DCHECK(data.is_explicit_request_read_time, InvalidArgument,
                     "Backfill request should already be using explicit read times.");
      PgsqlBackfillSpecPB spec;
      spec.ParseFromString(a2b_hex(request.backfill_spec()));
      if (!spec.next_row_key().empty()) {
        dockv::KeyBytes start_key_bytes(spec.next_row_key());
        RETURN_NOT_OK(start_sub_doc_key.FullyDecodeFrom(start_key_bytes.AsSlice()));
      }
    }
    RETURN_NOT_OK(data.ql_storage.GetIterator(
        request, projection, doc_read_context, data.txn_op_context, data.read_operation_data,
        start_sub_doc_key.doc_key(), data.pending_op, skip_seek, &result));
  }

  return std::move(result);
}

Result<std::unique_ptr<YQLRowwiseIteratorIf>> CreateYbctidIterator(
    const PgsqlReadOperationData& data, const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> read_context, const YbctidBounds& bounds,
    SkipSeek skip_seek) {
  return data.ql_storage.GetIteratorForYbctid(
      data.request.stmt_id(), projection, read_context, data.txn_op_context,
      data.read_operation_data, bounds, data.pending_op, skip_seek);
}

Status FilteringIterator::Init(
    const PgsqlReadOperationData& data,
    const PgsqlReadRequestMsg& request,
    const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> read_context) {
  // A column-list scan re-inits once per chunk. The filter is on the request, not the chunk.
  if (!filter_) {
    RETURN_NOT_OK(InitCommon(request, read_context.get().schema(), projection));
  }
  // For an index request the table iterator is positioned by tuple id, see FetchTuple.
  iterator_holder_ = VERIFY_RESULT(CreateIterator(
      data, request, projection, read_context, SkipSeek(request.has_index_request())));
  return Status::OK();
}

Status FilteringIterator::InitForYbctid(
    const PgsqlReadOperationData& data,
    const dockv::ReaderProjection& projection,
    std::reference_wrapper<const DocReadContext> read_context,
    const YbctidBounds& bounds) {
  RETURN_NOT_OK(InitCommon(data.request, read_context.get().schema(), projection));
  if (!iterator_holder_) {
    iterator_holder_ = VERIFY_RESULT(CreateYbctidIterator(
        data, projection, read_context, bounds, SkipSeek::kTrue));
  } else {
    Refresh();
  }
  return Status::OK();
}

void FilteringIterator::Refresh() {
  down_cast<DocRowwiseIterator&>(*iterator_holder_).Refresh(SeekFilter::kAll);
}

Result<FetchResult> FilteringIterator::FetchNext(dockv::PgTableRow* table_row) {
  if (!VERIFY_RESULT(iterator_holder_->PgFetchNext(table_row))) {
    return FetchResult::NotFound;
  }
  return CheckFilter(*table_row);
}

Result<bool> FilteringIterator::FetchNextMatch(dockv::PgTableRow* table_row) {
  for (;;) {
    if (!VERIFY_RESULT(iterator_holder_->PgFetchNext(table_row))) {
      return false;
    }
    if (VERIFY_RESULT(MatchFilter(*table_row))) {
      return true;
    }
  }
}

Result<FetchResult> FilteringIterator::FetchTuple(
    Slice tuple_id, dockv::PgTableRow* row, BoundToTuple bound_to_tuple) {
  if (bound_to_tuple) {
    iterator_holder_->SeekSingleTuple(tuple_id);
  } else {
    iterator_holder_->SeekTuple(tuple_id);
  }
  auto clear_tuple_bound = ScopeExit([this, bound_to_tuple] {
    if (bound_to_tuple) {
      iterator_holder_->ClearTupleBound();
    }
  });
  if (!VERIFY_RESULT(iterator_holder_->PgFetchNext(row)) ||
      iterator_holder_->GetTupleId() != tuple_id) {
    return FetchResult::NotFound;
  }
  return CheckFilter(*row);
}

bool FilteringIterator::NeedFilter(const PgsqlReadRequestMsg& request) {
  return !request.where_clauses().empty();
}

Status FilteringIterator::InitCommon(
    const PgsqlReadRequestMsg& request, const Schema& schema,
    const dockv::ReaderProjection& projection) {
  if (NeedFilter(request)) {
    filter_.emplace(VERIFY_RESULT(CreateFilter(request, schema, projection)));
  }
  return Status::OK();
}

Result<DocPgExprExecutor> FilteringIterator::CreateFilter(
    const PgsqlReadRequestMsg& request, const Schema& schema,
    const dockv::ReaderProjection& projection) {
  std::optional<int> version = request.has_expression_serialization_version()
    ? std::optional<int>(request.expression_serialization_version())
    : std::nullopt;

  DocPgExprExecutorBuilder builder(schema, projection);
  for (const auto& exp : request.where_clauses()) {
    RETURN_NOT_OK(builder.AddWhere(exp, version));
  }
  return builder.Build(request.col_refs());
}

Result<bool> FilteringIterator::MatchFilter(const dockv::PgTableRow& row) {
  return !filter_ || VERIFY_RESULT(filter_->Exec(row));
}

Result<FetchResult> FilteringIterator::CheckFilter(const dockv::PgTableRow& row) {
  return VERIFY_RESULT(MatchFilter(row)) ? FetchResult::Found : FetchResult::FilteredOut;
}

} // namespace yb::docdb
