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
//
// This file contains QLScanSpec that implements a QL scan specification.

#include "yb/qlexpr/ql_scanspec.h"

#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/value_type.h"

#include "yb/qlexpr/ql_expr.h"

#include "yb/util/logging.h"

namespace yb::qlexpr {

std::string QLBound::ToString() const {
  return YB_CLASS_TO_STRING(value, is_inclusive, is_lower_bound);
}

std::string QLRange::ToString() const {
  return YB_STRUCT_TO_STRING(min_bound, max_bound, is_not_null);
}

const std::optional<QLBound>& QLRange::Bound(SortingType sorting_type, BoundType bound_type) const {
  const auto sort_order = dockv::SortOrderFromColumnSchemaSortingType(sorting_type);

  // lower bound for ASC column and upper bound for DESC column -> min value
  // otherwise -> max value
  // for ASC col: lower -> min_bound; upper -> max_bound
  // for DESC   :       -> max_bound;       -> min_bound
  return (bound_type == BoundType::kLower) == (sort_order == SortOrder::kAscending)
             ? min_bound : max_bound;
}

bool QLRange::BoundIsInclusive(SortingType sorting_type, BoundType bound_type) const {
  const auto &ql_bound = Bound(sorting_type, bound_type);
  return ql_bound && ql_bound->IsInclusive();
}

template<class Factory>
auto QLRange::BoundAsHelper(
    Factory& factory, SortingType sorting_type, BoundType bound_type) const {
  const auto &ql_bound = Bound(sorting_type, bound_type);
  if (ql_bound) {
    return factory(ql_bound->GetValue(), sorting_type);
  }

  // If there is any constraint on this range, or if this is explicitly an IS NOT NULL condition,
  // then NULLs should not be included in this range. Note that GetQLRangeBoundIsInclusive defaults
  // to false in the absence of a range.
  if (min_bound || max_bound || is_not_null) {
    return factory(
        bound_type == BoundType::kLower ? dockv::KeyEntryType::kNullLow
                                        : dockv::KeyEntryType::kNullHigh);
  }

  // For unset use kLowest/kHighest to ensure we cover entire scanned range.
  return factory(
      bound_type == BoundType::kLower ? dockv::KeyEntryType::kLowest
                                      : dockv::KeyEntryType::kHighest);
}

Slice QLRange::BoundAsSlice(Arena& arena, SortingType sorting_type, BoundType bound_type) const {
  dockv::KeyEntryValueAsSliceFactory factory{arena};
  return BoundAsHelper(factory, sorting_type, bound_type);
}

dockv::KeyEntryValue QLRange::BoundAsPVal(SortingType sorting_type, BoundType bound_type) const {
  dockv::KeyEntryValueFactory factory;
  return BoundAsHelper(factory, sorting_type, bound_type);
}

//-------------------------------------- QL scan range --------------------------------------
QLScanRange::QLScanRange(const Schema& schema, const QLConditionPB& condition) {
  Init(schema, condition);
}

QLScanRange::QLScanRange(const Schema& schema, const LWQLConditionPB& condition) {
  Init(schema, condition);
}

QLScanRange::QLScanRange(const Schema& schema, const PgsqlConditionPB& condition) {
  Init(schema, condition);
}

QLScanRange::QLScanRange(const Schema& schema, const LWPgsqlConditionPB& condition) {
  Init(schema, condition);
}

template <class Value>
struct ColumnValue {
  bool lhs_is_column = false;

  // single column
  ColumnId column_id;

  // grouped columns
  const std::vector<ColumnId> column_ids;

  const Value* value = nullptr;

  explicit operator bool() const {
    return value != nullptr;
  }
};

template <class Col>
auto GetColumnValue(const Col& col) {
  CHECK_EQ(col.size(), 2) << AsString(col);
  auto it = col.begin();
  using ResultType = ColumnValue<typename std::remove_reference<decltype(it->value())>::type>;
  if (it->expr_case() == decltype(it->expr_case())::kColumnId) {
    ColumnId column_id(it->column_id());
    ++it;
    if (it->expr_case() == decltype(it->expr_case())::kValue) {
      return ResultType {
          .lhs_is_column = true,
          .column_id = column_id,
          .column_ids = {},
          .value = &it->value(),
      };
    }
    return ResultType();
  }
  if (it->expr_case() == decltype(it->expr_case())::kValue) {
    auto* value = &it->value();
    ++it;
    if (it->expr_case() == decltype(it->expr_case())::kColumnId) {
      return ResultType {
          .lhs_is_column = false,
          .column_id = ColumnId(it->column_id()),
          .column_ids = {},
          .value = value,
      };
    }
    return ResultType();
  }
  if (it->expr_case() == decltype(it->expr_case())::kTuple) {
    std::vector<ColumnId> column_ids;
    column_ids.reserve(it->tuple().elems().size());
    for (const auto& elem : it->tuple().elems()) {
      DCHECK(elem.has_column_id());
      column_ids.emplace_back(ColumnId(elem.column_id()));
    }
    ++it;

    if (it->expr_case() == decltype(it->expr_case())::kValue) {
      DCHECK(!column_ids.empty());
      auto result = ResultType {
          .lhs_is_column = true,
          .column_id = kInvalidColumnId,
          .column_ids = column_ids,
          .value = &it->value(),
      };
      return result;
    }
    return ResultType();
  }
  return ResultType();
}

namespace {

SortingType RangeSortingType(const Schema& schema, ColumnId column_id) {
  const auto idx = schema.find_column_by_id(column_id);
  return GetSortingType(schema, idx == Schema::kColumnNotFound ? kYbHashCodeColId : idx);
}

// QL bounds and IN options are ordered by value, and NULL has no value order.  The sorting type of
// the column decides which end of that order NULL takes, so that it matches the encoded key order.
// Returns true when NULL comes after every non-NULL value.
bool IsNullGreatestValue(SortingType sorting_type) {
  return (dockv::NullKeyEntryType(sorting_type) == dockv::KeyEntryType::kNullHigh) ==
         (dockv::SortOrderFromColumnSchemaSortingType(sorting_type) == SortOrder::kAscending);
}

// Three-way value comparison with NULL placed as IsNullGreatestValue describes.  Compare() and the
// QLValuePB comparison operators cannot be used for this, because they do not order NULL.
template <class Value>
int CompareWithNull(const Value& lhs, const Value& rhs, SortingType sorting_type) {
  const auto lhs_null = IsNull(lhs);
  const auto rhs_null = IsNull(rhs);
  if (lhs_null || rhs_null) {
    if (lhs_null == rhs_null) {
      return 0;
    }
    return rhs_null == IsNullGreatestValue(sorting_type) ? -1 : 1;
  }
  return Compare(lhs, rhs);
}

template <class SeqValuePB>
auto DoSortedInListValues(const SeqValuePB& in_list, SortingType sorting_type) {
  const auto& elems = in_list.elems();
  std::vector<decltype(&*elems.begin())> result;
  result.reserve(elems.size());
  for (const auto& elem : elems) {
    result.push_back(&elem);
  }
  DCHECK(result.empty() ||
         std::none_of(result.begin(), std::prev(result.end()),
                      [](const auto* elem) { return IsNull(*elem); }))
      << "The executor must send NULL as the last element of a scalar IN list";
  if (result.size() > 1 && IsNull(*result.back()) && !IsNullGreatestValue(sorting_type)) {
    std::rotate(result.begin(), std::prev(result.end()), result.end());
  }
  return result;
}

} // namespace

std::vector<const QLValuePB*> SortedInListValues(
    const QLSeqValuePB& in_list, SortingType sorting_type) {
  return DoSortedInListValues(in_list, sorting_type);
}

std::vector<const LWQLValuePB*> SortedInListValues(
    const LWQLSeqValuePB& in_list, SortingType sorting_type) {
  return DoSortedInListValues(in_list, sorting_type);
}

template <class Cond>
void QLScanRange::Init(const Schema& schema, const Cond& condition) {
  // Initialize the lower/upper bounds of each range column to null to mean it is unbounded.
  ranges_.reserve(schema.num_dockey_components());
  if (schema.has_yb_hash_code()) {
    ranges_.emplace(kYbHashCodeColId, QLRange());
  }

  for (size_t i = 0; i < schema.num_key_columns(); i++) {
    ranges_.emplace(schema.column_id(i), QLRange());
  }

  // Check if there are range and hash columns referenced in the operands.
  const auto& operands = condition.operands();
  bool has_range_column = false;
  bool has_hash_column = false;
  using ExprCase = decltype(operands.begin()->expr_case());
  for (const auto& operand : operands) {
    if (operand.expr_case() == ExprCase::kColumnId) {
      auto id = operand.column_id();
      has_range_column |= schema.is_range_column(ColumnId(id));
      has_hash_column |= (id == kYbHashCodeColId || schema.is_hash_key_column(ColumnId(id)));

    } else if (operand.expr_case() == ExprCase::kTuple) {
      for (auto const& elem : operand.tuple().elems()) {
        DCHECK(elem.has_column_id());
        auto id = elem.column_id();

        has_range_column |= schema.is_range_column(ColumnId(id));
        has_hash_column |= (id == kYbHashCodeColId || schema.is_hash_key_column(ColumnId(id)));
      }
    }

    if (has_range_column && has_hash_column) {
      break;
    }
  }

  bool is_inclusive = true;

  switch (condition.op()) {
    // For relational conditions, the ranges are as follows. If the column is not a range column,
    // just return since it doesn't impose a bound on a range column.
    case QL_OP_EQUAL: {
      if (has_range_column) {
        // - <column> = <value> --> min/max values = <value>
        auto column_value = GetColumnValue(operands);
        if (column_value) {
          auto& range = ranges_[column_value.column_id];
          QLLowerBound lower_bound(*column_value.value, true);
          QLUpperBound upper_bound(*column_value.value, true);
          range.min_bound = lower_bound;
          range.max_bound = upper_bound;
        }
      }
      return;
    }
    case QL_OP_LESS_THAN:
      is_inclusive = false;
      FALLTHROUGH_INTENDED;
    case QL_OP_LESS_THAN_EQUAL: {
      if (has_range_column) {
        auto column_value = GetColumnValue(operands);
        if (column_value) {
          if (column_value.lhs_is_column) {
            // - <column> <= <value> --> max_bound = <value>
            QLUpperBound bound(*column_value.value, is_inclusive);
            ranges_[column_value.column_id].max_bound = bound;
          } else {
            // - <value> <= <column> --> min_bound = <value>
            QLLowerBound bound(*column_value.value, is_inclusive);
            ranges_[column_value.column_id].min_bound = bound;
          }
        }
      }
      return;
    }
    case QL_OP_GREATER_THAN:
      is_inclusive = false;
      FALLTHROUGH_INTENDED;
    case QL_OP_GREATER_THAN_EQUAL: {
      if (has_range_column) {
        auto column_value = GetColumnValue(operands);
        if (column_value) {
          if (column_value.lhs_is_column) {
            // - <column> >= <value> --> min_bound = <value>
            QLLowerBound bound(*column_value.value, is_inclusive);
            ranges_.at(column_value.column_id).min_bound = bound;
          } else {
            // - <value> >= <column> --> max_bound = <value>
            QLUpperBound bound(*column_value.value, is_inclusive);
            ranges_.at(column_value.column_id).max_bound = bound;
          }
        }
      }
      return;
    }
    case QL_OP_BETWEEN: {
      if (has_range_column) {
        // <column> BETWEEN <value_1> <value_2>:
        // - min_bound = <value_1>
        // - max_bound = <value_2>
        CHECK(operands.size() == 3
              || operands.size() == 5);
        auto it = operands.begin();
        bool lower_bound_inclusive = true;
        bool upper_bound_inclusive = true;
        if (it->expr_case() == ExprCase::kColumnId) {
          const ColumnId column_id(it->column_id());
          ++it;
          if (it->expr_case() == ExprCase::kValue) {
            QLLowerBound bound(it->value(), lower_bound_inclusive);
            ranges_[column_id].min_bound = bound;
          }
          ++it;
          if (it->expr_case() == ExprCase::kValue) {
            QLUpperBound bound(it->value(), upper_bound_inclusive);
            ranges_[column_id].max_bound = bound;
          }

          if (operands.size() == 5) {
            ++it;
            if (it->expr_case() == ExprCase::kValue) {
              lower_bound_inclusive = it->value().bool_value();
            }
            ++it;
            if (it->expr_case() == ExprCase::kValue) {
              upper_bound_inclusive = it->value().bool_value();
            }

            if (!lower_bound_inclusive) {
              QLLowerBound bound(ranges_[column_id].min_bound->GetValue(), lower_bound_inclusive);
              ranges_[column_id].min_bound = bound;
            }

            if (!upper_bound_inclusive) {
              QLUpperBound bound(ranges_[column_id].max_bound->GetValue(), upper_bound_inclusive);
              ranges_[column_id].max_bound = bound;
            }
          }
        }
      }
      return;
    }
    case QL_OP_IN: {
      if (has_range_column) {
        auto column_value = GetColumnValue(operands);
        if (column_value) {
          // - <column> IN (<value>) --> min/max bounds = <value>
          // IN arguments should have already been de-duplicated and ordered by the executor.
          auto in_size = column_value.value->list_value().elems().size();
          if (in_size > 0) {
            if (column_value.column_ids.empty()) {
              auto& range = ranges_[column_value.column_id];
              const auto sorted = DoSortedInListValues(
                  column_value.value->list_value(),
                  RangeSortingType(schema, column_value.column_id));
              range.min_bound = QLLowerBound(*sorted.front(), true);
              range.max_bound = QLUpperBound(*sorted.back(), true);
            } else {
              std::vector<ColumnId> col_ids = column_value.column_ids;
              const auto& options = column_value.value->list_value().elems();
              size_t num_cols = col_ids.size();
              auto options_itr = options.begin();

              std::vector<SortingType> sorting_types;
              sorting_types.reserve(num_cols);
              for (const auto& col_id : col_ids) {
                sorting_types.push_back(RangeSortingType(schema, col_id));
              }

              std::vector<decltype(&*options.begin())> lower;
              std::vector<decltype(&*options.begin())> upper;
              // We are just setting default values for the upper and lower
              // bounds on the first iteration to populate the lower and upper
              // vectors.
              bool is_init_iteration = true;

              while(options_itr != options.end()) {
                DCHECK(options_itr->has_tuple_value());
                DCHECK_EQ(num_cols, options_itr->tuple_value().elems().size());
                auto tuple_itr = options_itr->tuple_value().elems().begin();
                auto l_itr = lower.begin();
                auto u_itr = upper.begin();
                auto sorting_itr = sorting_types.begin();
                while(tuple_itr != options_itr->tuple_value().elems().end()) {
                  if (PREDICT_FALSE(is_init_iteration)) {
                    lower.push_back(&*tuple_itr);
                    upper.push_back(&*tuple_itr);
                    ++tuple_itr;
                    continue;
                  }

                  if (CompareWithNull(*tuple_itr, **l_itr, *sorting_itr) < 0) {
                    *l_itr = &*tuple_itr;
                  }
                  if (CompareWithNull(**u_itr, *tuple_itr, *sorting_itr) < 0) {
                    *u_itr = &*tuple_itr;
                  }
                  ++tuple_itr;
                  ++l_itr;
                  ++u_itr;
                  ++sorting_itr;
                }
                is_init_iteration = false;
                ++options_itr;
              }

              auto l_itr = lower.begin();
              auto u_itr = upper.begin();
              for (size_t i = 0; i < col_ids.size(); ++i, ++l_itr, ++u_itr) {
                auto& range = ranges_[col_ids[i]];
                range.min_bound = QLLowerBound(**l_itr, true);
                range.max_bound = QLUpperBound(**u_itr, true);
              }
            }
          }
          has_in_range_options_ = true;
        }
      }

      // Check if there are hash columns as a part of IN options
      if(has_hash_column) {
        auto column_value = GetColumnValue(operands);
        if (column_value.column_ids.size() > 1) {
          for (const auto& col_id : column_value.column_ids) {
            if (col_id.ToUint64() == kYbHashCodeColId ||
                schema.is_hash_key_column(col_id)) {
              has_in_hash_options_ = true;
              break;
            }
          }
        }
      }
      return;
    }
    case QL_OP_IS_NOT_NULL: {
      if (has_range_column) {
        CHECK_EQ(operands.size(), 1);
        auto it = operands.begin();
        if (it->expr_case() == ExprCase::kColumnId) {
          const ColumnId column_id(it->column_id());
          auto& range = ranges_[column_id];
          range.is_not_null = true;
        }
      }
      return;
    }

      // For logical conditions, the ranges are union/intersect/complement of the operands' ranges.
    case QL_OP_AND: {
      CHECK_GT(operands.size(), 0);
      for (const auto& operand : operands) {
        CHECK_EQ(operand.expr_case(), ExprCase::kCondition);
        *this &= QLScanRange(schema, operand.condition());
      }
      return;
    }
    case QL_OP_OR: {
      CHECK_GT(operands.size(), 0);
      for (const auto& operand : operands) {
        CHECK_EQ(operand.expr_case(), ExprCase::kCondition);
        *this |= QLScanRange(schema, operand.condition());
      }
      return;
    }
    case QL_OP_NOT: {
      CHECK_EQ(operands.size(), 1);
      CHECK_EQ(operands.begin()->expr_case(), ExprCase::kCondition);
      *this = std::move(~QLScanRange(schema, operands.begin()->condition()));
      return;
    }

    case QL_OP_IS_NULL:      FALLTHROUGH_INTENDED;
    case QL_OP_IS_TRUE:      FALLTHROUGH_INTENDED;
    case QL_OP_IS_FALSE:     FALLTHROUGH_INTENDED;
    case QL_OP_NOT_EQUAL:    FALLTHROUGH_INTENDED;
    case QL_OP_LIKE:         FALLTHROUGH_INTENDED;
    case QL_OP_NOT_LIKE:     FALLTHROUGH_INTENDED;
    case QL_OP_NOT_IN:       FALLTHROUGH_INTENDED;
    case QL_OP_CONTAINS:     FALLTHROUGH_INTENDED;
    case QL_OP_CONTAINS_KEY: FALLTHROUGH_INTENDED;
    case QL_OP_NOT_BETWEEN:
      // No simple range can be deduced from these conditions. So the range will be unbounded.
      return;

    case QL_OP_EXISTS:     FALLTHROUGH_INTENDED;
    case QL_OP_NOT_EXISTS: FALLTHROUGH_INTENDED;
    case QL_OP_NOOP:
      break;

      // default: fall through
  }

  LOG(FATAL) << "Internal error: illegal or unknown operator " << condition.op();
}

QLBound::QLBound(const QLValuePB &value, bool is_inclusive, bool is_lower_bound)
    : value_(value),
      is_inclusive_(is_inclusive),
      is_lower_bound_(is_lower_bound) {}

QLBound::QLBound(const LWQLValuePB &value, bool is_inclusive, bool is_lower_bound)
    : value_(value.ToGoogleProtobuf()),
      is_inclusive_(is_inclusive),
      is_lower_bound_(is_lower_bound) {}

bool operator<(const QLBound& lhs, const QLBound& rhs) {
  CHECK_EQ(lhs.is_lower_bound_, rhs.is_lower_bound_);
  if (lhs.value_ == rhs.value_) {
    if (lhs.is_lower_bound_) {
      return lhs.is_inclusive_ && !rhs.is_inclusive_;
    }
    return !lhs.is_inclusive_ && rhs.is_inclusive_;
  }
  return lhs.value_ < rhs.value_;
}

bool operator==(const QLBound& lhs, const QLBound& rhs) {
  CHECK_EQ(lhs.is_lower_bound_, rhs.is_lower_bound_);
  return lhs.value_ == rhs.value_ && lhs.is_inclusive_ == rhs.is_inclusive_;
}

QLScanRange& QLScanRange::operator&=(const QLScanRange& other) {
  for (auto& elem : ranges_) {
    auto& range = elem.second;
    const auto& other_range = other.ranges_.at(elem.first);

    // Intersect operation:
    // - min_bound = max(min_bound, other_min_bound)
    // - max_bound = min(max_bound, other_max_bound)
    if (range.min_bound && other_range.min_bound) {
      range.min_bound = std::max(range.min_bound, other_range.min_bound);
    } else if (other_range.min_bound) {
      range.min_bound = other_range.min_bound;
    }

    if (range.max_bound && other_range.max_bound) {
      range.max_bound = std::min(range.max_bound, other_range.max_bound);
    } else if (other_range.max_bound) {
      range.max_bound = other_range.max_bound;
    }

    if (!range.min_bound && !range.max_bound) {
      range.is_not_null |= other_range.is_not_null;
    } else {
      // IS NOT NULL is covered by having a min_bound or a max_bound.
      range.is_not_null = false;
    }
  }
  has_in_range_options_ = has_in_range_options_ || other.has_in_range_options_;
  has_in_hash_options_ = has_in_hash_options_ || other.has_in_hash_options_;

  return *this;
}

QLScanRange& QLScanRange::operator|=(const QLScanRange& other) {
  for (auto& elem : ranges_) {
    auto& range = elem.second;
    const auto& other_range = other.ranges_.at(elem.first);

    // Union operation:
    // - min_bound = min(min_bound, other_min_bound)
    // - max_bound = max(max_bound, other_max_bound)
    if (range.min_bound && other_range.min_bound) {
      range.min_bound = std::min(range.min_bound, other_range.min_bound);
    } else if (!other_range.min_bound) {
      range.min_bound = std::nullopt;
    }

    if (range.max_bound && other_range.max_bound) {
      range.max_bound = std::max(range.max_bound, other_range.max_bound);
    } else if (!other_range.max_bound) {
      range.max_bound = std::nullopt;
    }

    if (!range.min_bound && !range.max_bound) {
      // A query that allows a null wins in an OR.
      range.is_not_null = range.is_not_null && other_range.is_not_null;
    }
  }
  has_in_range_options_ = has_in_range_options_ && other.has_in_range_options_;
  has_in_hash_options_ = has_in_hash_options_ && other.has_in_hash_options_;

  return *this;
}

QLScanRange& QLScanRange::operator~() {
  for (auto& elem : ranges_) {
    auto& range = elem.second;

    // Complement operation:
    if (range.min_bound && range.max_bound) {
      // If the condition's min and max values are defined, the negation of it will be
      // disjoint ranges at the two ends, which is not representable as a simple range. So
      // we will treat the result as unbounded, but omit NULLs.
      range.min_bound = std::nullopt;
      range.max_bound = std::nullopt;
      range.is_not_null = true;
    } else {
      // Otherwise, for one-sided range or unbounded range, the resulting min/max bounds are
      // just the reverse of the bounds.
      // Any inclusiveness flags are flipped in this case
      if (range.min_bound) {
        QLUpperBound bound(range.min_bound->GetValue(),
                           !range.min_bound->IsInclusive());
        range.max_bound = bound;
      }

      if (range.max_bound) {
        QLLowerBound bound(range.max_bound->GetValue(),
                           !range.max_bound->IsInclusive());
        range.min_bound = bound;
      }
    }
  }
  has_in_range_options_ = false;

  return *this;
}

QLScanRange& QLScanRange::operator=(QLScanRange&& other) {
  ranges_ = std::move(other.ranges_);
  return *this;
}

std::string QLScanRange::ToString() const {
  return YB_CLASS_TO_STRING(ranges, has_in_range_options, has_in_hash_options);
}

//-------------------------------------- QL scan spec ---------------------------------------

QLScanSpec::QLScanSpec(
    const Schema& schema, bool is_forward_scan, rocksdb::QueryId query_id,
    std::unique_ptr<const QLScanRange> range_bounds, size_t prefix_length,
    QLExprExecutorPtr executor, const ArenaPtr& arena)
    : QLScanSpec(
          schema, is_forward_scan, query_id, std::move(range_bounds), prefix_length,
          nullptr, nullptr, std::move(executor), arena) {}

QLScanSpec::QLScanSpec(
    const Schema& schema,
    bool is_forward_scan,
    rocksdb::QueryId query_id,
    std::unique_ptr<const QLScanRange> range_bounds,
    size_t prefix_length,
    QLConditionPBPtr condition,
    QLConditionPBPtr if_condition,
    QLExprExecutorPtr executor,
    const ArenaPtr& arena)
    : YQLScanSpec(
          YQL_CLIENT_CQL, schema, is_forward_scan, query_id, std::move(range_bounds),
          prefix_length, arena),
      condition_(condition),
      if_condition_(if_condition),
      executor_(std::move(executor)) {
  if (!executor_) {
    executor_ = std::make_shared<QLExprExecutor>();
  }
}

// Evaluate the WHERE condition for the given row.
Status QLScanSpec::Match(const QLTableRow& table_row, bool* match) const {
  VLOG_IF_WITH_FUNC(4, condition_ != nullptr) << "Condition: " << AsString(condition_);
  VLOG_IF_WITH_FUNC(4, if_condition_ != nullptr) << "If condition: " << AsString(if_condition_);
  *match = VERIFY_RESULT(executor_->EvalCondition(condition_, table_row)) &&
           VERIFY_RESULT(executor_->EvalCondition(if_condition_, table_row));
  return Status::OK();
}

//-------------------------------------- QL scan spec ---------------------------------------

namespace {

template <class SeqValuePB>
auto DoGetTuplesSortedByOrdering(
    const SeqValuePB& options, const Schema& schema, bool is_forward_scan,
    const ColumnListVector& col_idxs) {
  std::vector<decltype(&*options.elems().begin())> options_elems;
  options_elems.reserve(options.elems().size());
  for (const auto& value : options.elems()) {
    options_elems.push_back(&value);
  }
  std::sort(
      options_elems.begin(), options_elems.end(),
      [&schema, is_forward_scan, &col_idxs](const auto& t1, const auto& t2) {
        DCHECK(t1->has_tuple_value());
        DCHECK(t2->has_tuple_value());
        const auto& tuple1 = t1->tuple_value();
        const auto& tuple2 = t2->tuple_value();
        DCHECK(tuple1.elems().size() == tuple2.elems().size());
        auto li = tuple1.elems().begin();
        auto ri = tuple2.elems().begin();
        for (decltype(tuple1.elems().size()) i = 0; i < tuple1.elems().size(); ++i, ++li, ++ri) {
          auto sorting_type = GetSortingType(schema, col_idxs[i]);
          const auto cmp = CompareWithNull(*li, *ri, sorting_type);
          if (cmp == 0) {
            continue;
          }
          auto is_reverse_order =
               is_forward_scan ^ (sorting_type == SortingType::kAscending ||
                                  sorting_type == SortingType::kAscendingNullsLast ||
                                  sorting_type == SortingType::kNotSpecified);
          return (cmp < 0) != is_reverse_order;
        }
        return false;
      });
  return options_elems;
}

} // namespace

std::string ScanBounds::ToString() const {
  return YB_STRUCT_TO_STRING((lower, dockv::DocKey::DebugSliceToString(lower.AsSlice())),
                             (upper, dockv::DocKey::DebugSliceToString(upper.AsSlice())),
                             trivial);
}

std::vector<const QLValuePB*> GetTuplesSortedByOrdering(
    const QLSeqValuePB& options, const Schema& schema, bool is_forward_scan,
    const ColumnListVector& col_idxs) {
  return DoGetTuplesSortedByOrdering(options, schema, is_forward_scan, col_idxs);
}

std::vector<const LWQLValuePB*> GetTuplesSortedByOrdering(
    const LWQLSeqValuePB& options, const Schema& schema, bool is_forward_scan,
    const ColumnListVector& col_idxs) {
  return DoGetTuplesSortedByOrdering(options, schema, is_forward_scan, col_idxs);
}

}  // namespace yb::qlexpr
