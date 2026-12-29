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

#include <atomic>
#include <string>
#include <variant>

#include "yb/common/hybrid_time.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/schema.h"

#include "yb/docdb/deadline_info.h"
#include "yb/docdb/doc_pgsql_scanspec.h"
#include "yb/docdb/doc_ql_scanspec.h"
#include "yb/docdb/doc_reader.h"
#include "yb/docdb/intent_aware_iterator.h"
#include "yb/docdb/key_bounds.h"
#include "yb/docdb/ql_rowwise_iterator_interface.h"
#include "yb/docdb/read_operation_data.h"

#include "yb/dockv/pg_key_decoder.h"
#include "yb/dockv/subdocument.h"
#include "yb/dockv/value.h"

#include "yb/qlexpr/ql_scanspec.h"

#include "yb/rocksdb/db.h"

#include "yb/util/operation_counter.h"
#include "yb/util/status_fwd.h"

namespace yb::docdb {

YB_STRONGLY_TYPED_BOOL(AddTablePrefixToKey);

// In tests we could set doc mode to kAny to allow fetching PgTableRow for CQL table.
YB_DEFINE_ENUM(DocMode, (kGeneric)(kFlat)(kAny));

// An SQL-mapped-to-document-DB iterator.
class DocRowwiseIterator final : public YQLRowwiseIteratorIf {
 public:
  DocRowwiseIterator(const dockv::ReaderProjection &projection,
                     std::reference_wrapper<const DocReadContext> doc_read_context,
                     const TransactionOperationContext& txn_op_context,
                     const DocDB& doc_db,
                     const ReadOperationData& read_operation_data,
                     std::reference_wrapper<const ScopedRWOperation> pending_op);

  DocRowwiseIterator(const dockv::ReaderProjection& projection,
                     std::shared_ptr<DocReadContext> doc_read_context,
                     const TransactionOperationContext& txn_op_context,
                     const DocDB& doc_db,
                     const ReadOperationData& read_operation_data,
                     ScopedRWOperation&& pending_op);

  ~DocRowwiseIterator() override;

  void SetSchema(const Schema& schema);

  // Init scan iterator.
  Status InitForTableType(
      TableType table_type, Slice sub_doc_key = Slice(), SkipSeek skip_seek = SkipSeek::kFalse,
      AddTablePrefixToKey add_table_prefix_to_key = AddTablePrefixToKey::kFalse);
  // Init QL read scan.
  Status Init(
      const qlexpr::YQLScanSpec& spec, SkipSeek skip_seek = SkipSeek::kFalse,
      AllowVariableBloomFilter allow_variable_bloom_filter = AllowVariableBloomFilter::kFalse,
      AvoidUselessNextInsteadOfSeek avoid_useless_next_instead_of_seek =
          AvoidUselessNextInsteadOfSeek::kFalse);

  bool IsFetchedRowStatic() const override;

  Slice row_key() const { return row_key_; }

  // Returns the tuple id of the current tuple. The tuple id returned is the serialized DocKey
  // and without the cotable id.
  Slice GetTupleId() const override;

  // Seeks to the given tuple by its id. The tuple id should be the serialized DocKey and without
  // the cotable id.
  void SeekTuple(
      Slice tuple_id, UpdateFilterKey update_filter_key = UpdateFilterKey::kTrue) override;

  // Past the tuple, a fetch would step over the entries the read does not see one at a time, e.g.
  // ones written after the read time. Without its own upper bound, the iterator seeks as SeekTuple.
  void SeekSingleTuple(Slice tuple_id) override;

  void ClearTupleBound() override;

  // Returns true if tuple was fetched, false otherwise.
  Result<bool> FetchTuple(Slice tuple_id, qlexpr::QLTableRow* row) override;

  // Retrieves the next key to read after the iterator finishes for the given page.
  Result<dockv::SubDocKey> GetSubDocKey(ReadKey read_key) override;

  Slice GetRowKey() const override;

  void set_debug_dump(bool value) { debug_dump_ = value; }

  const Schema& schema() const {
    return *schema_;
  }

  const dockv::SchemaPackingStorage& schema_packing_storage();

  std::string ToString() const override;

  // Check if liveness column exists. Should be called only after HasNext() has been called to
  // verify the row exists.
  bool LivenessColumnExists() const;

  Result<ReadRestartData> GetReadRestartData() override;

  void UpdateFilterKey(Slice user_key_for_filter);
  void Seek(Slice key);

  void SeekToDocKeyPrefix(Slice doc_key_prefix) override;

  void SetUpperBound(Slice upper_bound) override;

  // Refreshes the iterator if it was in finished state.
  // filter - filter mode that should be used with refreshed iterator.
  void Refresh(SeekFilter filter);

  HybridTime TEST_MaxSeenHt() override;

  // key slice should point to block of memory, that contains kHighest after the end.
  // So extended slice could be used as upperbound.
  Result<bool> PgFetchNext(dockv::PgTableRow* table_row) override;

  void SetCollectRowControlFields(bool value) {
    collect_row_control_fields_ = value;
  }

  const dockv::ValueControlFields& row_control_fields() const;

  Result<HybridTime> row_control_fields_write_ht() const;

  bool TEST_is_flat_doc() const {
    return doc_mode_ == DocMode::kFlat;
  }

  void TEST_force_allow_fetch_pg_table_row() {
    CHECK(!use_fast_backward_scan_); // Refer to doc_mode_ description.
    doc_mode_ = DocMode::kAny;
  }

  bool TEST_use_fast_backward_scan() const {
    return use_fast_backward_scan_;
  }

 private:
  void CheckInitOnce();

  // Initialize iter_key_ and update the row_key_.
  // full_row - whether is keys is related to full row value. For instance packed row.
  Status InitIterKey(Slice key, bool full_row);

  // Parse the row_key_ and copy key required key columns to row.
  Status CopyKeyColumnsToRow(const dockv::ReaderProjection& projection, qlexpr::QLTableRow* row);
  Status CopyKeyColumnsToRow(const dockv::ReaderProjection& projection, dockv::PgTableRow* row);

  template <class Row>
  Status DoCopyKeyColumnsToRow(const dockv::ReaderProjection& projection, Row* row);

  // Increments statistics for total keys found, obsolete keys (past cutoff or no) if applicable.
  //
  // Obsolete keys include keys that are tombstoned, TTL expired, and read-time filtered.
  // If an obsolete key has a write time before the current history cutoff, records
  // a separate statistic in addition as they can be cleaned in a compaction.
  void IncrementKeyFoundStats(const bool obsolete, const EncodedDocHybridTime& write_time);

  void FinalizeKeyFoundStats();

  Slice shared_key_prefix() const;
  Slice upperbound() const;

  // Exclusive upper bound of the whole scan, as configured by Init: the scan spec bound when it
  // has one, otherwise the table upper bound.
  Slice GetInitialUpperBound() const;

  Status InitIterator(
      const BloomFilterOptions& bloom_filter,
      AvoidUselessNextInsteadOfSeek avoid_useless_next_instead_of_seek,
      const rocksdb::QueryId query_id = rocksdb::kDefaultQueryId,
      std::shared_ptr<rocksdb::ReadFileFilter> file_filter = nullptr);

  Result<bool> DoFetchNext(
      qlexpr::QLTableRow* table_row,
      const dockv::ReaderProjection* projection,
      qlexpr::QLTableRow* static_row,
      const dockv::ReaderProjection* static_projection) override;

  template <class TableRow>
  Result<bool> FetchNextImpl(TableRow table_row);

  void SeekPrevDocKey(Slice key);

  // Resets the state left by the previous fetch. A fetch marks the iterator as done once it
  // reaches a bound, e.g. the tuple bound of a missing tuple or the end of a sample block. A seek
  // starts at a new position, so fetching has to resume.
  void ResetFetchState();

  // Returns tuple_id with the cotable id or colocation id of the table, if any, prepended.
  Slice TupleKey(Slice tuple_id);

  void ConfigureForYsql();
  void InitResult();

  // For reverse scans, moves the iterator to the first kv-pair of the previous row after having
  // constructed the current row. For forward scans nothing is necessary because GetSubDocument
  // ensures that the iterator will be positioned on the first kv-pair of the next row.
  // row_finished - true when current row was fully iterated. So we would not have to perform
  // extra Seek in case of full scan.
  // current_fetched_row_skipped is true if we skipped processing the most recently fetched row.
  Status AdvanceIteratorToNextDesiredRow(bool row_finished,
                                         bool current_fetched_row_skipped);

  // Read next row into a value map using the specified projection.
  Status FillRow(qlexpr::QLTableRow* table_row, const dockv::ReaderProjection* projection);

  struct QLTableRowPair {
    qlexpr::QLTableRow* table_row;
    const dockv::ReaderProjection* projection;
    qlexpr::QLTableRow* static_row;
    const dockv::ReaderProjection* static_projection;
  };

  Result<DocReaderResult> FetchRow(const FetchedEntry& fetched_entry, dockv::PgTableRow* table_row);
  Result<DocReaderResult> FetchRow(const FetchedEntry& fetched_entry, QLTableRowPair table_row);

  Status FillRow(QLTableRowPair table_row);
  Status FillRow(dockv::PgTableRow* table_row);

  bool is_initialized_ = false;

 private:
  // The schema for all columns, not just the columns we're scanning.
  const std::shared_ptr<DocReadContext> doc_read_context_holder_;
  // Used to maintain ownership of doc_read_context_.
  const DocReadContext& doc_read_context_;
  const Schema* schema_;

  const TransactionOperationContext txn_op_context_;

  bool is_forward_scan_ = true;

  const ReadOperationData read_operation_data_;

  const DocDB doc_db_;

  // We keep the "pending operation" counter incremented for the lifetime of this iterator so that
  // RocksDB does not get destroyed while the iterator is still in use.
  // Must be declared before db_iter_, i.e. destroyed after it: a tablet shutdown parked on this
  // counter resumes as soon as it is released and destroys the RocksDB instances, while tearing
  // down the RocksDB iterators owned by db_iter_ still touches the DB (CleanupIteratorState ->
  // DBImpl::PurgeObsoleteFiles). See issue #33496.
  ScopedRWOperation pending_op_holder_;
  const ScopedRWOperation& pending_op_ref_;

  // A copy of the bound key of the end of the scan range (if any). We stop scan if iterator
  // reaches this point. This is exclusive bound for forward scans and inclusive bound for
  // reverse scans.
  bool has_bound_key_ = false;
  dockv::KeyBytes bound_key_;

  IntentAwareIteratorPtr db_iter_;
  std::unique_ptr<ScanChoices> scan_choices_;

  // Indicates whether we've already finished iterating.
  bool done_ = false;

  bool fetched_row_static_ = false;

  // The current row's primary key. It is set to lower bound in the beginning.
  dockv::KeyBytes row_key_;

  const dockv::ReaderProjection& projection_;
  std::optional<dockv::PgKeyDecoder> pg_key_decoder_;

  // Key for seeking a YSQL tuple. Used only when the table has a cotable id.
  std::optional<dockv::KeyBytes> tuple_key_;

  dockv::KeyBytes tuple_upper_bound_;
  bool tuple_bound_set_ = false;

  TableType table_type_;
  bool ignore_ttl_ = false;
  bool collect_row_control_fields_ = false;

  bool debug_dump_ = false;

  // History cutoff is derived from the retention policy (if present) for statistics
  // collection.
  // If no retention policy is present, an "invalid" history cutoff will be used by default
  // (i.e. all write times will be before the cutoff).
  EncodedDocHybridTime history_cutoff_;
  size_t keys_found_ = 0;
  size_t obsolete_keys_found_ = 0;
  size_t obsolete_keys_found_past_cutoff_ = 0;

  KeyBuffer prefix_buffer_;
  // Upper bound set by SetUpperBound, empty otherwise. upperbound_scope_ refers to it while it is
  // set.
  KeyBuffer upper_bound_;
  std::optional<IntentAwareIteratorUpperboundScope> upperbound_scope_;
  std::optional<IntentAwareIteratorLowerboundScope> lowerbound_scope_;

  // NB! Doc mode runtime change is not supported as it's value may be used in InitIterator()
  // to configure usage of fast backward scan.
  DocMode doc_mode_ = DocMode::kGeneric;

  // Points to appropriate alternative owned by result_ field.
  std::optional<dockv::SubDocument> row_;

  std::unique_ptr<DocDBTableReader> doc_reader_;

  // DocReader result returned by the previous fetch.
  DocReaderResult prev_doc_found_ = DocReaderResult::kNotFound;

  bool use_fast_backward_scan_ = false;

  DeadlineInfo deadline_info_;

  SeekFilter seek_filter_ = SeekFilter::kAll;

  EncodedDocHybridTime max_seen_ht_checkpoint_{DocHybridTime::kMin};
};

}  // namespace yb::docdb
