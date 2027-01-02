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
#include <vector>

#include "yb/qlexpr/ql_scanspec.h"

#include "yb/docdb/doc_ql_scanspec.h"
#include "yb/docdb/docdb_fwd.h"
#include "yb/dockv/key_bytes.h"

#include "yb/rocksdb/options.h"

#include "yb/util/result.h"

namespace yb::docdb {

using PgsqlConditionPBPtr = rpc::AnyMessagePtrBase<
    const PgsqlConditionPB*, const LWPgsqlConditionPB*>;

// PgsqlReadRequestPB.encoded_hash_keys split into key components.
struct HashKeyOptions {
  // yb_hash_code, then the key columns of the components.
  std::vector<ColumnId> col_ids;
  // col_ids.size() components per key, keys in scan order.
  std::vector<Slice> components;

  static Result<HashKeyOptions> Decode(
      const LWPgsqlEncodedKeysPB& keys, const Schema& schema, bool is_forward_scan);
};

// DocDB variant of scanspec.
class DocPgsqlScanSpec : public qlexpr::YQLScanSpec {
 public:
  // Scan for the specified doc_key.
  DocPgsqlScanSpec(const Schema& schema,
                   const rocksdb::QueryId query_id,
                   const dockv::DocKey& doc_key,
                   const std::optional<int32_t> hash_code = std::nullopt,
                   const std::optional<int32_t> max_hash_code = std::nullopt,
                   const dockv::DocKey& start_doc_key = DefaultStartDocKey(),
                   bool is_forward_scan = true,
                   const size_t prefix_length = 0);

  // Scan for the given hash key, a condition, and optional doc_key.
  //
  // Note: std::reference_wrapper is used instead of raw lvalue reference to prevent
  // temporary objects usage. The following code wont compile:
  //
  // DocPgsqlScanSpec spec(...{} /* hashed_components */, {} /* range_components */...);
  DocPgsqlScanSpec(const Schema& schema,
                   const rocksdb::QueryId query_id,
                   const ArenaPtr& arena,
                   const std::vector<Slice>& encoded_hashed_components,
                   std::reference_wrapper<const dockv::KeyEntryValues> range_components,
                   PgsqlConditionPBPtr condition,
                   std::optional<int32_t> hash_code,
                   std::optional<int32_t> max_hash_code,
                   const dockv::DocKey& start_doc_key = DefaultStartDocKey(),
                   bool is_forward_scan = true,
                   const dockv::DocKey& lower_doc_key = DefaultStartDocKey(),
                   const dockv::DocKey& upper_doc_key = DefaultStartDocKey(),
                   const size_t prefix_length = 0,
                   const HashKeyOptions* hash_key_options = nullptr);

  DocPgsqlScanSpec(const Schema& schema,
                   const PgsqlConditionPB* condition);

  // Limits the scan to encoded keys in [start, end). An empty key means no limit on that side.
  void LimitBounds(Slice start, Slice end);

  // Returns the lower/upper range components of the key.
  dockv::KeyEntryValues RangeComponents(
      qlexpr::BoundType bound_type,
      std::vector<bool>* inclusivities = nullptr) const override;

  const std::shared_ptr<std::vector<qlexpr::OptionList>>& options() const override {
    return options_;
  }

  const std::vector<ColumnId>& options_indexes() const override { return options_col_ids_; }

  const ColGroupHolder& options_groups() const override { return options_groups_; }

 private:
  static const dockv::DocKey& DefaultStartDocKey();

  dockv::KeyEntryValues DoRangeComponents(
      qlexpr::BoundType bound_type,
      std::vector<bool>* inclusivities = nullptr,
      bool* trivial = nullptr) const;

  void CompleteBounds();

  // Returns the lower/upper doc key based on the passed hashed components and range components
  // field.
  qlexpr::ScanBounds CalculateBounds(
      const std::vector<Slice>& encoded_hashed_components, const Schema& schema) const;

  // Initialize options_ if range columns have one or more options (i.e. using EQ/IN
  // conditions). Otherwise options_ will stay null and we will only use the range_bounds for
  // scanning.
  template <class ConditionPB>
  void InitOptions(const ConditionPB& condition);

  // The range/hash value options if set (possibly more than one due to IN conditions).
  std::shared_ptr<std::vector<qlexpr::OptionList>> options_;

  // Ids of key columns that have filters such as h1 IN (1, 5, 6, 9) or r1 IN (5, 6, 7)
  std::vector<ColumnId> options_col_ids_;

  // The range_components are owned by the caller of QLScanSpec.
  const dockv::KeyEntryValues* range_components_;

  // Groups of column indexes found from the filters.
  // Eg: If we had an incoming filter of the form (r1, r3, r4) IN ((1,2,5), (5,4,3), ...)
  // AND r2 <= 5
  // where (r1,r2,r3,r4) is the primary key of this table, then
  // options_groups_ would contain the groups {0,2,3} and {1}.
  ColGroupHolder options_groups_;

  // Hash code is used if encoded_hashed_components vector is empty.
  // hash values are positive int16_t.
  const std::optional<int32_t> hash_code_;

  // Max hash code is used if encoded_hashed_components vector is empty.
  // hash values are positive int16_t.
  const std::optional<int32_t> max_hash_code_;

  // Starting doc key when requested by the client.
  const dockv::KeyBytes start_doc_key_;

  DISALLOW_COPY_AND_ASSIGN(DocPgsqlScanSpec);
};

}  // namespace yb::docdb
