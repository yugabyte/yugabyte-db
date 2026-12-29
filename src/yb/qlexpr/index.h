//--------------------------------------------------------------------------------------------------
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
// Classes that implement secondary index.
//--------------------------------------------------------------------------------------------------

#pragma once

#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/functional/hash.hpp>

#include "yb/common/common_fwd.h"
#include "yb/common/column_id.h"
#include "yb/common/common.pb.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/gutil/stl_util.h"

#include "yb/qlexpr/qlexpr_fwd.h"

#include "yb/util/memory/arena_list.h"
#include "yb/util/status.h"

namespace yb::qlexpr {

// A class to maintain the information of an index.
class IndexInfo {
 public:
  // added_ht is when the index was added to the tablet, valid only for the index's own table on a
  // tablet. The tablet backfills a vector index as of that time, so it is the birth time of a
  // vector index that has none in pb.
  IndexInfo(const IndexInfoPB& pb, HybridTime added_ht);
  IndexInfo(const IndexInfo& rhs);
  IndexInfo(IndexInfo&& rhs);
  IndexInfo();
  ~IndexInfo();

  void ToPB(IndexInfoPB* pb) const;

  const TableId& table_id() const { return table_id_; }
  const TableId& indexed_table_id() const { return indexed_table_id_; }
  uint32_t schema_version() const { return schema_version_; }
  bool is_local() const { return is_local_; }
  bool is_unique() const { return is_unique_; }

  const std::vector<IndexColumn>& columns() const { return columns_; }
  const IndexColumn& column(const size_t idx) const;
  size_t hash_column_count() const { return hash_column_count_; }
  size_t range_column_count() const { return range_column_count_; }
  size_t key_column_count() const { return hash_column_count_ + range_column_count_; }

  const std::vector<ColumnId>& indexed_hash_column_ids() const {
    return indexed_hash_column_ids_;
  }
  const std::vector<ColumnId>& indexed_range_column_ids() const {
    return indexed_range_column_ids_;
  }
  IndexPermissions index_permissions() const { return index_permissions_; }

  std::shared_ptr<const IndexInfoPB_WherePredicateSpecPB>& where_predicate_spec() const {
    return where_predicate_spec_;
  }

  // Return column ids that are primary key columns of the indexed table.
  std::vector<ColumnId> index_key_column_ids() const;

  // Index primary key columns of the indexed table only?
  bool PrimaryKeyColumnsOnly(const Schema& indexed_schema) const;

  // Is column covered by this index? (Note: indexed columns are always covered)
  bool IsColumnCovered(ColumnId column_id) const;
  bool IsColumnCovered(const std::string& column_name) const;

  // Check if this INDEX contain the column being referenced by the given selected expression.
  // - If found, return the location of the column (columns_[loc]).
  // - Otherwise, return -1.
  int32_t IsExprCovered(const std::string& expr_content) const;

  // Are read operations allowed to use the index?  During CREATE INDEX, reads are not allowed until
  // the index backfill is successfully completed.
  bool HasReadPermission() const { return index_permissions_ == INDEX_PERM_READ_WRITE_AND_DELETE; }

  // Should write operations to the index update the index table?  This includes INSERT and UPDATE.
  bool HasWritePermission() const {
    return index_permissions_ >= INDEX_PERM_WRITE_AND_DELETE &&
           index_permissions_ <= INDEX_PERM_WRITE_AND_DELETE_WHILE_REMOVING;
  }

  // Should delete operations to the index update the index table?  This includes DELETE and UPDATE.
  bool HasDeletePermission() const {
    return index_permissions_ >= INDEX_PERM_DELETE_ONLY &&
           index_permissions_ <= INDEX_PERM_DELETE_ONLY_WHILE_REMOVING;
  }

  // Is the index being backfilled?
  bool IsBackfilling() const { return index_permissions_ == INDEX_PERM_DO_BACKFILL; }

  const std::string& backfill_error_message() const {
    return backfill_error_message_;
  }

  // Non-OK only when backfill failed. Unlike backfill_error_message, preserves the error codes
  // of the status backfill failed with.
  const Status& backfill_status() const {
    return backfill_status_;
  }

  uint64_t num_rows_read_from_table_for_backfill() const {
    return num_rows_read_from_table_for_backfill_;
  }

  double num_rows_backfilled_in_index() const {
    return num_rows_backfilled_in_index_;
  }

  HybridTime birth_time() const {
    return birth_time_;
  }

  IndexInfoPB::BirthTimeState birth_time_state() const {
    return birth_time_state_;
  }

  const std::string& birth_time_pending_txn_id() const {
    return birth_time_pending_txn_id_;
  }

  HybridTime birth_time_check_start() const {
    return birth_time_check_start_;
  }

  std::string ToString() const;

  // Same as "IsExprCovered" but only search the key columns.
  std::optional<size_t> FindKeyIndex(const std::string& key_name) const;

  bool use_mangled_column_name() const { return use_mangled_column_name_; }

  bool has_index_by_expr() const {
    return has_index_by_expr_;
  }

  // Check if this index is dependent on the given column.
  bool CheckColumnDependency(ColumnId column_id) const;

  // Should account for every field in IndexInfo.
  static bool TEST_Equals(const IndexInfo& lhs, const IndexInfo& rhs);

  size_t DynamicMemoryUsage() const;

  bool is_vector_index() const;

  const PgVectorIdxOptionsPB& vector_idx_options() const {
    return *vector_idx_options_;
  }

 private:
  const TableId table_id_;            // Index table id.
  const TableId indexed_table_id_;    // Indexed table id.
  const uint32_t schema_version_ = 0; // Index table's schema version.
  const bool is_local_ = false;       // Whether this is a local index.
  const bool is_unique_ = false;      // Whether this is a unique index.
  const std::vector<IndexColumn> columns_; // Index columns.
  const size_t hash_column_count_ = 0;     // Number of hash columns in the index.
  const size_t range_column_count_ = 0;    // Number of range columns in the index.
  const std::vector<ColumnId> indexed_hash_column_ids_;  // Hash column ids in the indexed table.
  const std::vector<ColumnId> indexed_range_column_ids_; // Range column ids in the indexed table.
  const IndexPermissions index_permissions_ = INDEX_PERM_READ_WRITE_AND_DELETE;
  const std::string backfill_error_message_;
  const Status backfill_status_;
  const uint64_t num_rows_read_from_table_for_backfill_ = 0;
  const double num_rows_backfilled_in_index_ = 0;
  const HybridTime birth_time_ = HybridTime::kInvalid;
  const IndexInfoPB::BirthTimeState birth_time_state_ = IndexInfoPB::BIRTH_TIME_FINAL;
  const std::string birth_time_pending_txn_id_;
  const HybridTime birth_time_check_start_ = HybridTime::kInvalid;

  // Column ids covered by the index (include indexed columns).
  std::unordered_set<ColumnId, boost::hash<ColumnIdRep>> covered_column_ids_;

  // Newer INDEX use mangled column name instead of ID.
  bool use_mangled_column_name_ = false;
  bool has_index_by_expr_ = false;

  mutable std::shared_ptr<const IndexInfoPB_WherePredicateSpecPB> where_predicate_spec_ = nullptr;

  std::optional<PgVectorIdxOptionsPB> vector_idx_options_;
};

// A map to look up an index by its index table id.
// TODO: Rewrite IndexMap be std::unordered_map instead of extending it.
class IndexMap : public UnorderedStringMap<TableId, IndexInfo> {
 public:
  explicit IndexMap(const google::protobuf::RepeatedPtrField<IndexInfoPB>& indexes);
  explicit IndexMap(const ArenaList<LWIndexInfoPB>& indexes);
  IndexMap() {}

  void FromPB(const google::protobuf::RepeatedPtrField<IndexInfoPB>& indexes);
  void ToPB(google::protobuf::RepeatedPtrField<IndexInfoPB>* indexes) const;

  Result<const IndexInfo*> FindIndex(TableIdView index_id) const;

  size_t DynamicMemoryUsage() const;

  // Has to be custom because IndexInfo does not define ==.
  static bool TEST_Equals(const IndexMap& lhs, const IndexMap& rhs);
};

}  // namespace yb::qlexpr
