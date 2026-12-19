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
#include <optional>
#include <string>
#include <tuple>

#include "yb/common/cdr_metadata.h"
#include "yb/common/pgsql_protocol.pb.h"

#include "yb/docdb/doc_expr.h"
#include "yb/docdb/doc_operation.h"
#include "yb/docdb/intent_aware_iterator.h"
#include "yb/docdb/ql_rowwise_iterator_interface.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/pg_row.h"
#include "yb/dockv/reader_projection.h"

#include "yb/util/operation_counter.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/write_buffer.h"

namespace yb::docdb {

YB_STRONGLY_TYPED_BOOL(IsUpsert);

bool ShouldYsqlPackRow(bool has_cotable_id);

// Returns the time a read should stop at: ysql_scan_deadline_margin_ms before its deadline.
CoarseTimePoint StopScanTime(const ReadOperationData& data);

class PgsqlWriteOperation :
    public DocOperationBase<DocOperationType::PGSQL_WRITE_OPERATION, PgsqlWriteRequestMsg>,
    public DocExprExecutor {
 public:
  PgsqlWriteOperation(std::reference_wrapper<const PgsqlWriteRequestMsg> request,
                      DocReadContextPtr doc_read_context,
                      const TransactionOperationContext& txn_op_context,
                      rpc::Sidecars* sidecars);

  // Initialize PgsqlWriteOperation. Content of request will be swapped out by the constructor.
  Status Init(PgsqlResponseMsg* response);
  bool RequireReadSnapshot() const override;

  const PgsqlWriteRequestMsg& request() const { return request_; }
  PgsqlResponseMsg* response() const { return response_; }

  Result<bool> HasDuplicateUniqueIndexValue(const DocOperationApplyData& data);
  Result<bool> HasDuplicateUniqueIndexValueBackward(const DocOperationApplyData& data);
  Result<bool> HasDuplicateUniqueIndexValue(
      const DocOperationApplyData& data,
      const ReadHybridTime& read_time,
      IntraTxnWriteId write_id = kMaxWriteId);
  Result<DocHybridTime> FindOldestOverwrittenTimestamp(
      IntentAwareIterator* iter,
      const dockv::SubDocKey& sub_doc_key,
      HybridTime min_hybrid_time);

  // Execute write.
  Status Apply(const DocOperationApplyData& data) override;

  // Only simple IOC inserts can use the lock-free row check.
  // For all other cases, we must apply the row.
  // YSQL pushes down ON CONFLICT DO NOTHING only for single-row inserts, never for packed or
  // backfill inserts, so checking the statement type and the action is enough.
  bool CanSkipOnConflictWithoutLocks() const {
    return CanSkipOnConflictWithoutLocks(request_);
  }

  static bool CanSkipOnConflictWithoutLocks(const PgsqlWriteRequestMsg& request);

  Result<bool> TrySkipOnConflictWithoutLocks(const DocOperationApplyData& data);

  bool pk_is_known() const {
    return pk_is_known_;
  }

 private:
  void ClearResponse() override;

  void SetOnConflictSkipped();

  // Insert, update, delete, and colocated truncate operations.
  Status ApplyInsert(
      const DocOperationApplyData& data, IsUpsert is_upsert = IsUpsert::kFalse);
  Status ApplyUpdate(const DocOperationApplyData& data);
  Status ApplyDelete(const DocOperationApplyData& data, const bool is_persist_needed);
  Status ApplyTruncateColocated(const DocOperationApplyData& data);
  Status ApplyFetchSequence(const DocOperationApplyData& data);

  Status DeleteRow(const dockv::DocPath& row_path, DocWriteBatch* doc_write_batch,
                   const ReadOperationData& read_operation_data);

  // Filled in only when the caller asks for it, which it does only for a replication apply.
  struct ExistingRowFacts {
    // Unset when the row was written locally - a local write stamps nothing.
    std::optional<CdrMetadata> cdr_metadata;
    // DocDB write time of the row version, always known.
    HybridTime write_ht;
    // On an index tablet, the base table row this entry points at.
    std::string index_base_ybctid;
  };

  // Reading current row before operating on it.
  // Returns true if row was present.
  Result<bool> ReadRow(
      const DocOperationApplyData& data, dockv::PgTableRow* table_row,
      ExistingRowFacts* facts = nullptr);
  Result<bool> ReadRow(
      const DocOperationApplyData& data, dockv::PgTableRow* table_row,
      const dockv::ReaderProjection& projection, ExistingRowFacts* facts);
  Result<bool> ReadRow(
      const DocOperationApplyData& data, const dockv::DocKey& doc_key,
      dockv::PgTableRow* table_row, const dockv::ReaderProjection& projection,
      ExistingRowFacts* facts);

  Result<bool> ReadRowForConflictFacts(
      const DocOperationApplyData& data, dockv::PgTableRow* table_row);

  bool RefuseOnConflict(const DocOperationApplyData& data);

  Status PopulateResultSet(const dockv::PgTableRow* table_row);

  // Reading path to operate on.
  Status GetDocPaths(GetDocPathsMode mode,
                     DocPathsToLock *paths,
                     IsolationLevel *level) const override;

  class RowPackContext;

  template <typename Value>
  Status DoInsertColumn(
      const DocOperationApplyData& data, ColumnId column_id, const ColumnSchema& column,
      Value&& column_value, RowPackContext* pack_context);

  Status InsertColumn(
      const DocOperationApplyData& data, const PgsqlColumnValueMsg& column_value,
      RowPackContext* pack_context);

  template <typename Value>
  Status DoUpdateColumn(
      const DocOperationApplyData& data, ColumnId column_id, const ColumnSchema& column,
      Value&& value, RowPackContext* pack_context);

  Status UpdateColumn(
      const DocOperationApplyData& data, const dockv::PgTableRow& table_row,
      const PgsqlColumnValueMsg& column_value, dockv::PgTableRow* returning_table_row,
      qlexpr::LWExprResult* result, RowPackContext* pack_context);

  // Handle removal of a single vector caused by any reason.
  Status FillRemovedVectorId(
      const DocOperationApplyData& data, const dockv::PgTableRow& table_row, ColumnId column_id);
  // Handle removal of vectors caused by applying DELETE statement.
  Status HandleDeletedVectorIds(
      const DocOperationApplyData& data, const dockv::PgTableRow& table_row);
  // Handle removal of vectors caused by applying UPDATE statement.
  Status HandleUpdatedVectorIds(
      const DocOperationApplyData& data, const dockv::PgTableRow& table_row);

  const dockv::ReaderProjection& projection() const;

  const dockv::ReaderProjection& ConflictFactsProjection(
      const DocOperationApplyData& data) const;

  //------------------------------------------------------------------------------------------------
  // Context.
  DocReadContextPtr doc_read_context_;
  mutable std::optional<dockv::ReaderProjection> projection_;
  mutable std::optional<dockv::ReaderProjection> conflict_facts_projection_;
  mutable ColumnId index_base_ybctid_column_ = kInvalidColumnId;
  const TransactionOperationContext txn_op_context_;

  // Input arguments.
  PgsqlResponseMsg* response_ = nullptr;

  // TODO(neil) Output arguments.
  // UPDATE, DELETE, INSERT operations should return total number of new or changed rows.

  // Doc key and encoded doc key for the primary key.
  dockv::DocKey doc_key_;
  RefCntPrefix encoded_doc_key_;

  // Rows result requested.
  rpc::Sidecars* const sidecars_;

  int64_t result_rows_ = 0;
  WriteBufferPos row_num_pos_;
  WriteBuffer* write_buffer_ = nullptr;
  const bool ysql_skip_row_lock_for_update_;
  bool pk_is_known_ = false;
};

struct PgsqlReadOperationData {
  const ReadOperationData& read_operation_data;
  bool is_explicit_request_read_time;
  const PgsqlReadRequestMsg& request;
  const DocReadContext& doc_read_context;
  const DocReadContext* index_doc_read_context;
  const TransactionOperationContext& txn_op_context;
  const YQLStorageIf& ql_storage;
  const ScopedRWOperation& pending_op;
  DocVectorIndexPtr vector_index;
  bool table_has_vector_deletion = false;
  // Partition of the tablet serving the read. A column_lists page that ends between chunks names
  // this tablet as the next partition, so the follow-up resumes here even after a split.
  std::shared_ptr<const dockv::Partition> partition = nullptr;
};

class PgsqlReadOperation {
 public:
  // Construct and access methods.
  PgsqlReadOperation(std::reference_wrapper<const PgsqlReadOperationData> data,
                     LWPgsqlResponsePB& response,
                     WriteBuffer* result_buffer,
                     ReadRestartData* read_restart_data)
      : data_(data), request_(data_.request), response_(response), result_buffer_(result_buffer),
        read_restart_data_(read_restart_data) {
  }

  const PgsqlReadRequestMsg& request() const { return data_.request; }
  PgsqlResponseMsg& response() { return response_; }

  // Driver of the execution for READ operators for the given conditions in Protobuf request.
  // The protobuf request carries two different types of arguments.
  // - Scalar argument: The query condition is represented by one set of values. For example, each
  //   of the following scalar protobuf requests will carry one "ybctid" (ROWID).
  //     SELECT ... WHERE ybctid = y1;
  //     SELECT ... WHERE ybctid = y2;
  //     SELECT ... WHERE ybctid = y3;
  //
  // - Batch argument: The query condition is represented by many sets of values. For example, a
  //   batch protobuf will carry many ybctids.
  //     SELECT ... WHERE ybctid IN (y1, y2, y3)
  Result<size_t> Execute();

 private:
  // Execute a READ operator for a given scalar argument. Processor is picked from
  // request_.is_aggregate() by the caller so the row loop is specialized at compile time.
  template <class Processor>
  Result<std::tuple<size_t, bool>> ExecuteScalar();

  // Execute a READ operator for a given batch of keys. Processor as in ExecuteScalar.
  template <class Processor, class KeyProvider>
  Result<std::tuple<size_t, bool>> ExecuteBatchKeys(KeyProvider& key_provider);

  Result<std::tuple<size_t, bool>> ExecuteSample();

  Result<std::tuple<size_t, bool>> ExecuteSampleBlockBased();

  // Only for backward compatibility with older releases which expect ExecuteSampleBlockBased
  // to perform both stages for colocated tables in one run.
  Result<std::tuple<size_t, bool>> DEPRECATED_ExecuteSampleBlockBasedColocated();

  void BindReadTimeToPagingState(const ReadHybridTime& read_time);

  // Checks whether we have processed enough rows for a page and sets the appropriate paging
  // state in the response object.
  Result<bool> SetPagingState(
      YQLRowwiseIteratorIf* iter, const Schema& schema, const ReadHybridTime& read_time,
      ReadKey page_from_read_key);

  Result<size_t> ExecuteVectorLSMSearch(const PgVectorReadOptionsMsg& options);

  //------------------------------------------------------------------------------------------------
  const PgsqlReadOperationData& data_;
  const PgsqlReadRequestMsg& request_;
  PgsqlResponseMsg& response_;
  WriteBuffer* const result_buffer_;
  ReadRestartData* const read_restart_data_;

  YQLRowwiseIteratorIf::UniPtr table_iter_;
  // Read restart data of iterators a column_lists scan replaced between chunks. Execute() reads
  // restart data only from the final table_iter_ / index_iter_.
  ReadRestartData replaced_iter_read_restart_data_;
  YQLRowwiseIteratorIf::UniPtr index_iter_;
  // Read restart data of the vector search intents scan, filter and reverse mapping reader, which
  // table_iter_ does not cover.
  ReadRestartData vector_search_read_restart_data_;
  // Rows read while processing this request, counted once each.  PgsqlRequestMetricsPB in
  // pgsql_protocol.proto defines what that means.
  uint64_t scanned_table_rows_ = 0;
  uint64_t scanned_index_rows_ = 0;
  Status delayed_failure_;
};

Status GetIntents(
    const PgsqlReadRequestMsg& request, const Schema& schema, IsolationLevel level,
    LWKeyValueWriteBatchPB* out);

class PgsqlLockOperation :
    public DocOperationBase<DocOperationType::PGSQL_LOCK_OPERATION, PgsqlLockRequestMsg> {
 public:
  PgsqlLockOperation(std::reference_wrapper<const PgsqlLockRequestMsg> request,
                     const TransactionOperationContext& txn_op_context);

  bool RequireReadSnapshot() const override {
    return false;
  }

  const PgsqlLockRequestMsg& request() const { return request_; }
  PgsqlResponseMsg* response() const { return response_; }

  // Init doc_key_ and encoded_doc_key_.
  Status Init(PgsqlResponseMsg* response, const DocReadContextPtr& doc_read_context);

  Status Apply(const DocOperationApplyData& data) override;

  // Reading path to operate on.
  Status GetDocPaths(GetDocPathsMode mode,
                     DocPathsToLock *paths,
                     IsolationLevel *level) const override;

  std::string ToString() const override;

  dockv::IntentTypeSet GetIntentTypes(IsolationLevel isolation_level) const override;

 private:
  void ClearResponse() override;

  Result<bool> LockExists(const DocOperationApplyData& data);

  const TransactionOperationContext txn_op_context_;

  // Input arguments.
  PgsqlResponseMsg* response_ = nullptr;

  // The key of the advisory lock to be locked.
  dockv::DocKey doc_key_;
  RefCntPrefix encoded_doc_key_;
};

}  // namespace yb::docdb
