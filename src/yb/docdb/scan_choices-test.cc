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

#include <memory>
#include <string>

#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/pgsql_protocol.pb.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"

#include "yb/docdb/doc_pgsql_scanspec.h"
#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/hash_column_list_scan.h"
#include "yb/docdb/hybrid_scan_choices.h"
#include "yb/docdb/scan_choices.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/partition.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/casts.h"

#include "yb/util/memory/arena.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/yb_partition.h"

using std::string;

namespace yb {
namespace docdb {

using dockv::DocKey;
using dockv::KeyEntryValue;

const Schema test_range_schema(
    {ColumnSchema("r1", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r2", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     // Non-key columns
     ColumnSchema("payload", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue)},
    {10_ColId, 11_ColId, 12_ColId});

const Schema test_range_schema_3col(
    {ColumnSchema("r1", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r2", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r3", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     // Non-key columns
     ColumnSchema("payload", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue)},
    {10_ColId, 11_ColId, 12_ColId, 13_ColId});

const Schema test_range_schema_6col(
    {ColumnSchema("r1", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r2", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r3", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r4", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r5", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
     ColumnSchema("r6", DataType::INT32, ColumnKind::RANGE_DESC_NULL_FIRST),
     // Non-key columns
     ColumnSchema("payload", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue)},
    {10_ColId, 11_ColId, 12_ColId, 13_ColId, 14_ColId, 15_ColId, 16_ColId});

struct TestOptionRange {
  TestOptionRange(std::optional<int> lower_, bool lower_inclusive_,
                  std::optional<int> upper_, bool upper_inclusive_,
                  SortOrder sort_order_)
      : lower(lower_), lower_inclusive(lower_inclusive_),
        upper(upper_), upper_inclusive(upper_inclusive_),
        sort_order(sort_order_) {
  }

  TestOptionRange(int begin, int end, SortOrder sort_order = SortOrder::kAscending)
      : TestOptionRange(begin, true, end, true, sort_order) {}

  TestOptionRange(int value, SortOrder sort_order = SortOrder::kAscending) // NOLINT
      : TestOptionRange(value, value, sort_order) {}

  TestOptionRange(int bound, bool upper, SortOrder sort_order = SortOrder::kAscending)
      : TestOptionRange(
            upper ? std::optional<int>() : bound,
            !upper,
            upper ? bound : std::optional<int>(),
            upper,
            sort_order) {}

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(
        lower, lower_inclusive, upper, upper_inclusive,
        (sort_order, sort_order == SortOrder::kAscending ? "ASC" : "DSC"));
  }

  std::optional<int> lower;
  bool lower_inclusive;
  std::optional<int> upper;
  bool upper_inclusive;
  SortOrder sort_order;
};

bool BoundEquals(
    std::optional<int> lhs, SortOrder sort_order, Slice rhs, qlexpr::BoundType bound_type) {
  if (lhs) {
    auto bytes = KeyEntryValue::Int32(*lhs, sort_order).ToKeyBytes();
    return bytes.AsSlice() == rhs;
  }
  auto expected_entry_type = bound_type == qlexpr::BoundType::kLower
      ? KeyEntryType::kNullLow : KeyEntryType::kNullHigh;
  return dockv::DecodeKeyEntryType(rhs) == expected_entry_type;
}

bool operator==(const TestOptionRange& lhs, const OptionRange& rhs) {
  return lhs.lower_inclusive == rhs.lower_inclusive() &&
         lhs.upper_inclusive == rhs.upper_inclusive() &&
         BoundEquals(lhs.lower, lhs.sort_order, rhs.lower(), qlexpr::BoundType::kLower) &&
         BoundEquals(lhs.upper, lhs.sort_order, rhs.upper(), qlexpr::BoundType::kUpper);
}

std::ostream& operator<<(std::ostream& lhs, const TestOptionRange& rhs) {
  return lhs << rhs.ToString();
}

class TestCondition {
 public:
  TestCondition(std::vector<ColumnId> &&lhs, yb::QLOperator op, std::vector<std::vector<int>> &&rhs)
      : lhs_{std::move(lhs)}, op_{op}, rhs_{std::move(rhs)} {}

  std::vector<ColumnId> lhs_;
  yb::QLOperator op_;
  std::vector<std::vector<int>> rhs_;
};

class ScanChoicesTest : public YBTest {
 protected:
  void SetupCondition(PgsqlConditionPB *cond_ptr, const std::vector<TestCondition> &conds);
  void InitializeScanChoicesInstance(const Schema& schema, const PgsqlConditionPB& cond);
  void InitializeScanChoicesInstance(const Schema& schema, const DocPgsqlScanSpec& spec);

  // What PrepareIterator does with the scan's lower bound.
  Result<bool> SkipTargetsUpToLowerBound();

  bool IsScanChoicesFinished();
  void AdjustForRangeConstraints();
  void CheckOptions(const std::vector<std::vector<TestOptionRange>>& expected);
  void CheckSkipTargetsUpTo(
      const Schema &schema,
      const std::vector<TestCondition> &conds,
      const std::vector<std::pair<std::vector<int>, std::vector<int>>> &test_targs);

  // Test case implementation.
  Status TestSimpleInFilterHybridScan();
  Status TestSimplePartialFilterHybridScan();
  Status TestSimpleMixedFilterHybridScan();
  void TestOptionIteration(
      const Schema& schema,
      const std::vector<TestCondition>& conds,
      const std::vector<std::vector<TestOptionRange>>& expected);

 private:
  const Schema *current_schema_;
  std::unique_ptr<HybridScanChoices> choices_;
};

void AssertChoicesEqual(
    const std::vector<TestOptionRange>& lhs, const std::vector<OptionRange>& rhs) {
  EXPECT_EQ(lhs.size(), rhs.size());
  for (size_t i = 0; i < lhs.size(); i++) {
    EXPECT_TRUE(lhs[i] == rhs[i]) << "Expected: " << lhs[i] << " But got " << rhs[i];
  }
}

void ScanChoicesTest::SetupCondition(
    PgsqlConditionPB *cond_ptr, const std::vector<TestCondition> &conds) {
  PgsqlConditionPB &cond = *cond_ptr;
  cond.set_op(QL_OP_AND);

  for (auto it : conds) {
    auto cond1 = cond.add_operands()->mutable_condition();
    cond1->set_op(it.op_);
    auto &lhs = it.lhs_;
    auto &rhs = it.rhs_;

    auto lhs_operand = cond1->add_operands();
    lhs_operand->set_column_id(lhs[0]);
    if (lhs.size() > 1) {
      lhs_operand->Clear();
      auto lhs_tup = lhs_operand->mutable_tuple();
      for (auto lhs_col : lhs) {
        lhs_tup->add_elems()->set_column_id(lhs_col);
      }
    }

    auto rhs_op = cond1->add_operands();

    if (rhs.size() > 1) {
      auto options = rhs_op->mutable_value()->mutable_list_value();
      for (auto rhs_opt : rhs) {
        if (rhs_opt.size() == 1) {
          options->add_elems()->set_int32_value(rhs_opt[0]);
        } else {
          auto tup = options->add_elems()->mutable_tuple_value();
          for (auto opt_val : rhs_opt) {
            tup->add_elems()->set_int32_value(opt_val);
          }
        }
      }
    } else {
      auto rhs_opt = rhs[0];
      if (rhs_opt.size() == 1) {
        rhs_op->mutable_value()->set_int32_value(rhs[0][0]);
      } else {
        auto tup = rhs_op->mutable_value()->mutable_tuple_value();
        for (auto rhs_opt_val : rhs_opt) {
          tup->add_elems()->set_int32_value(rhs_opt_val);
        }
      }
    }
  }
}

// Initializes an instance of ScanChoices in choices_
void ScanChoicesTest::InitializeScanChoicesInstance(
    const Schema& schema, const PgsqlConditionPB& cond) {
  dockv::KeyEntryValues empty_components;
  DocPgsqlScanSpec spec(
      schema, rocksdb::kDefaultQueryId, nullptr, {}, empty_components,
      PgsqlConditionPBPtr(&cond), std::nullopt /* hash_code */, std::nullopt /* max_hash_code */,
      DocKey(), true);
  InitializeScanChoicesInstance(schema, spec);
}

void ScanChoicesTest::InitializeScanChoicesInstance(
    const Schema& schema, const DocPgsqlScanSpec& spec) {
  auto doc_read_context = DocReadContext::TEST_Create(schema);
  current_schema_ = &schema;
  const auto& bounds = spec.bounds();
  choices_ = down_pointer_cast<HybridScanChoices>(CHECK_RESULT(ScanChoices::Create(
      doc_read_context, spec, bounds, {}, AllowVariableBloomFilter::kFalse,
      BloomFilterPolicyGroup::kHashOrFirstRange)));
}

Result<bool> ScanChoicesTest::SkipTargetsUpToLowerBound() {
  return choices_->SkipTargetsUpTo(choices_->lower_doc_key_);
}

bool ScanChoicesTest::IsScanChoicesFinished() {
  return choices_->Finished() ||
         choices_->scan_target_.AsSlice() >= choices_->upper_doc_key_;
}

// Utility function to help the test iterate past a range option that originate from a
// non-trivial range constraint. Suppose we had range options
// {[2,2]*, [3,3]}, {[4,9]*}, {[5,5]*} with the active ones marked by * and
// current_scan_target_ is {2,4,+Inf} which is expected to be the result of
// SkipTargetsUpTo({2,4,5}) followed by a DoneWithCurrentTarget(). In this case,
// for the purposes of the option iteration in CheckOption, we want to iterate to the next
// set of active options. Usually, in the real world, we will invoke SkipTargetsUpTo on a higher
// row from the associated table such as {2,9,5} in order to trigger the move to the next set of
// active options but we have no such table in this test file.
// So in order to emulate that behavior, this function adjusts a given current_scan_target_ that
// might contain a +Inf as a result of a range constraint and activates the next set of options.
// In the given example, this function would take the current_scan_target_ value of {2,4,+Inf},
// produce {2,9,5} and invoke SkipTargetsUpTo + DoneWithCurrentTargets to move on to the next set
// of active options.
void ScanChoicesTest::AdjustForRangeConstraints() {
  if (IsScanChoicesFinished()) {
    return;
  }

  EXPECT_FALSE(choices_->Finished());
  auto cur_target = choices_->scan_target_.AsSlice();
  dockv::DocKeyDecoder decoder(cur_target);
  EXPECT_OK(decoder.DecodeToKeys());
  KeyEntryValue cur_val;
  // The size of the dockey we have found so far that does not need adjustment
  size_t valid_size = 0;

  // Size of the dockey we have read so far
  size_t prev_size = 0;
  auto cur_opts = choices_->TEST_GetCurrentOptions();
  for (size_t i = 0; i < current_schema_->num_range_key_columns(); i++) {
    if (i < cur_opts.size()) {
      EXPECT_OK(decoder.DecodeKeyEntryValue(&cur_val));
    }

    if (i == cur_opts.size() || cur_val.IsInfinity()) {
      dockv::KeyBytes new_target;
      new_target.Reset(cur_target.Prefix(valid_size));
      ASSERT_GE(i, 1);

      auto is_inclusive = cur_opts[i - 1].upper_inclusive();
      auto sorttype = current_schema_->column(i - 1).sorting_type();
      auto sortorder =
          sorttype == SortingType::kAscending || sorttype == SortingType::kAscendingNullsLast
          ? SortOrder::kAscending : SortOrder::kDescending;

      auto j = i - 1;
      if (is_inclusive) {
        // If column i - 1 was inclusive, we move that column up by one to move
        // the previous OptionRange for column i - 1.
        auto upper = ASSERT_RESULT(KeyEntryValue::FullyDecodeFromKey(cur_opts[j].upper()));
        KeyEntryValue::Int32(upper.GetInt32() + 1, sortorder).AppendToKey(&new_target);
        j++;
      }

      for (; j < current_schema_->num_range_key_columns(); j++) {
        if (j < cur_opts.size()) {
          new_target.AppendRawBytes(cur_opts[j].upper());
        } else {
          new_target.AppendKeyEntryType(dockv::KeyEntryType::kHighest);
        }
      }

      EXPECT_OK(choices_->SkipTargetsUpTo(new_target));
      // We don't have to invoke DoneWithCurrentTarget to move on to the next set of options
      // if the upper bound we adjusted to was non-inclusive. SkipTargetsUpTo should've shifted
      // the set of active options in this case.
      if (is_inclusive && !IsScanChoicesFinished()) {
        EXPECT_OK(choices_->DoneWithCurrentTarget(false, false));
      }
      return;
    }
    valid_size = prev_size;
    prev_size += cur_val.ToKeyBytes().size();
  }
}

// Validate the list of options that choices_ iterates over and the given expected list
void ScanChoicesTest::CheckOptions(const std::vector<std::vector<TestOptionRange>>& expected) {
  auto expected_it = expected.begin();
  dockv::KeyBytes target;
  // We don't test for backwards scan yet
  ASSERT_TRUE(choices_->is_forward_scan_);

  while (!IsScanChoicesFinished()) {
    auto cur_opts = choices_->TEST_GetCurrentOptions();
    EXPECT_NE(expected_it, expected.end());
    AssertChoicesEqual(*expected_it, cur_opts);
    for (auto opt : cur_opts) {
      // We don't support testing for (a,b) options where a and b are finite
      // values as of now.
      ASSERT_TRUE((opt.lower_inclusive() || opt.upper_inclusive()) ||
                   dockv::DecodeKeyEntryType(opt.upper()) == dockv::KeyEntryType::kHighest);
      target.AppendRawBytes(opt.lower_inclusive() ? opt.lower() : opt.upper());
    }
    target.AppendGroupEnd();
    EXPECT_OK(choices_->SkipTargetsUpTo(target));
    if (!IsScanChoicesFinished()) {
      EXPECT_OK(choices_->DoneWithCurrentTarget(false, false));
    }
    AdjustForRangeConstraints();
    expected_it++;
    target.Clear();
  }
}

void ScanChoicesTest::TestOptionIteration(
    const Schema& schema,
    const std::vector<TestCondition>& conds,
    const std::vector<std::vector<TestOptionRange>>& expected) {
  PgsqlConditionPB cond;
  SetupCondition(&cond, conds);
  InitializeScanChoicesInstance(schema, cond);
  CheckOptions(expected);
}

// Check pairs of inputs and outputs of SkipTargetsUpTo
void ScanChoicesTest::CheckSkipTargetsUpTo(
    const Schema &schema,
    const std::vector<TestCondition> &conds,
    const std::vector<std::pair<std::vector<int>, std::vector<int>>> &test_targs) {
  PgsqlConditionPB cond;
  SetupCondition(&cond, conds);
  InitializeScanChoicesInstance(schema, cond);

  for (auto [target, expected] : test_targs) {
    dockv::KeyEntryValues target_keyentries;
    dockv::KeyEntryValues expected_keyentries;
    for (size_t i = 0; i < target.size(); i++) {
      SortingType sorttype = schema.column(i).sorting_type();
      SortOrder sortorder = (sorttype == SortingType::kAscending ||
          sorttype == SortingType::kAscendingNullsLast) ? SortOrder::kAscending :
          SortOrder::kDescending;

      target_keyentries.push_back(KeyEntryValue::Int32(target[i], sortorder));
      expected_keyentries.push_back(KeyEntryValue::Int32(expected[i], sortorder));
    }

    auto target_keybytes = DocKey(target_keyentries).Encode();
    Slice target_slice = target_keybytes.AsSlice();
    EXPECT_OK(choices_->SkipTargetsUpTo(target_slice));

    auto expected_keybytes = DocKey(expected_keyentries).Encode();
    Slice expected_slice = expected_keybytes.AsSlice();
    EXPECT_TRUE(choices_->CurrentTargetMatchesKey(expected_slice))
        << "Expected: " << DocKey::DebugSliceToString(expected_slice)
        << "but got: " << DocKey::DebugSliceToString(choices_->scan_target_.AsSlice());
  }
}

// Tests begin here
TEST_F(ScanChoicesTest, SimpleInFilterHybridScan) {
  std::vector<TestCondition> conds =
      {{{10_ColId}, QL_OP_IN, {{5}, {6}}},
       {{11_ColId}, QL_OP_IN, {{5}, {6}}}};
  const Schema &schema = test_range_schema;

  TestOptionIteration(schema, conds, {{{5}, {5}}, {{5}, {6}}, {{6}, {5}}, {{6}, {6}}});
  CheckSkipTargetsUpTo(schema, conds, {{{4, 4}, {5, 5}}, {{5, 7}, {6, 5}}});
}

TEST_F(ScanChoicesTest, SimplePartialFilterHybridScan) {
  std::vector<TestCondition> conds =
    {{{10_ColId}, QL_OP_IN, {{5}, {6}}}};
  const Schema &schema = test_range_schema;

  TestOptionIteration(schema, conds, {{{5}}, {{6}}});
}

TEST_F(ScanChoicesTest, SimpleMixedFilterHybridScan) {
  std::vector<TestCondition> conds =
      {{{10_ColId}, QL_OP_LESS_THAN_EQUAL, {{21}}},
       {{11_ColId}, QL_OP_IN, {{5}, {6}}}};
  const Schema &schema = test_range_schema;

  TestOptionIteration(schema, conds, {{{21, true}, {5}}, {{21, true}, {6}}});
  CheckSkipTargetsUpTo(schema, conds, {{{10, 4}, {10, 5}}, {{11, 6}, {11, 6}}});
}

TEST_F(ScanChoicesTest, SimpleTupleFilterHybridScan) {
  std::vector<TestCondition> conds =
      {{{10_ColId, 12_ColId}, QL_OP_IN, {{10, 21}, {11, 9}, {11, 18}, {12, 4}}},
       {{11_ColId}, QL_OP_IN, {{5}, {6}}}};
  const Schema &schema = test_range_schema_3col;

  TestOptionIteration(
      schema,
      conds,
      {{{10}, {5}, {21}},
       {{10}, {6}, {21}},
       {{11}, {5}, {9}},
       {{11}, {5}, {18}},
       {{11}, {6}, {9}},
       {{11}, {6}, {18}},
       {{12}, {5}, {4}},
       {{12}, {6}, {4}}});
  CheckSkipTargetsUpTo(
      schema,
      conds,
      {{{10, 6, 22}, {11, 5, 9}},
       {{11, 7, 18}, {12, 5, 4}}});
}

TEST_F(ScanChoicesTest, MixedTupleFilterHybridScan) {
  std::vector<TestCondition> conds =
      {{{10_ColId, 12_ColId, 13_ColId}, QL_OP_IN, {{10, 21, 11},
                                                   {11, 9, 3},
                                                   {11, 18, 4},
                                                   {12, 4, 23}}},
       {{14_ColId}, QL_OP_GREATER_THAN_EQUAL, {{10}}},
       {{11_ColId, 15_ColId}, QL_OP_IN, {{11, 12}, {11, 23}, {14, 10}}}};
  const Schema &schema = test_range_schema_6col;

  TestOptionIteration(
      schema,
      conds,
      {{{10}, {11}, {21}, {11}, {10, false}, {23, SortOrder::kDescending}},
       {{10}, {11}, {21}, {11}, {10, false}, {12, SortOrder::kDescending}},
       {{10}, {14}, {21}, {11}, {10, false}, {10, SortOrder::kDescending}},
       {{11}, {11}, {9}, {3}, {10, false}, {23, SortOrder::kDescending}},
       {{11}, {11}, {9}, {3}, {10, false}, {12, SortOrder::kDescending}},
       {{11}, {11}, {18}, {4}, {10, false}, {23, SortOrder::kDescending}},
       {{11}, {11}, {18}, {4}, {10, false}, {12, SortOrder::kDescending}},
       {{11}, {14}, {9}, {3}, {10, false}, {10, SortOrder::kDescending}},
       {{11}, {14}, {18}, {4}, {10, false}, {10, SortOrder::kDescending}},
       {{12}, {11}, {4}, {23}, {10, false}, {23, SortOrder::kDescending}},
       {{12}, {11}, {4}, {23}, {10, false}, {12, SortOrder::kDescending}},
       {{12}, {14}, {4}, {23}, {10, false}, {10, SortOrder::kDescending}}});
  CheckSkipTargetsUpTo(
      schema,
      conds,
      {{{11, 13, 9, 3, 12, 11}, {11, 14, 9, 3, 10, 10}},
       {{12, 11, 4, 23, 14, 22}, {12, 11, 4, 23, 14, 12}}});
}

namespace {

// The encoded keys that ExpandHashColumnListChunk added to request.
size_t HashColumnListChunkKeyCount(const LWPgsqlReadRequestPB& request) {
  return request.encoded_hash_keys().keys().size();
}

} // namespace

// A chunk with no permutation in the tablet's hash range builds no request, so nothing is scanned.
TEST_F(ScanChoicesTest, HashColumnListsNoPermutationInTablet) {
  const Schema schema(
      {ColumnSchema("h", DataType::INT32, ColumnKind::HASH),
       ColumnSchema("r", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
       ColumnSchema("payload", DataType::INT32, ColumnKind::VALUE, Nullable::kTrue)},
      {10_ColId, 11_ColId, 12_ColId});

  ThreadSafeArena arena;
  LWPgsqlReadRequestPB request(&arena);
  auto* value = request.mutable_column_lists()->add_column_list()->mutable_list_value()
      ->add_elems();
  value->set_int32_value(1);
  std::string compound;
  AppendToKey(*value, &compound);
  const uint16_t permutation_hash = YBPartition::HashColumnCompoundValue(compound);
  const int32_t tablet_hash = permutation_hash == 0 ? 1 : permutation_hash - 1;
  request.set_hash_code(tablet_hash);
  request.set_max_hash_code(tablet_hash);

  ThreadSafeArena chunk_arena;
  const auto expanded = ASSERT_RESULT(ExpandHashColumnListChunk(
      schema, request, HashColumnListChunk(), chunk_arena));
  ASSERT_EQ(expanded.request, nullptr);
  ASSERT_EQ(expanded.cursor.end, 1U);
  ASSERT_TRUE(expanded.cursor.exhausted);

  // The same permutation in range is scanned through the encoded hash key option group.
  request.set_hash_code(permutation_hash);
  request.set_max_hash_code(permutation_hash);
  const auto in_range = ASSERT_RESULT(ExpandHashColumnListChunk(
      schema, request, HashColumnListChunk(), chunk_arena));
  ASSERT_NE(in_range.request, nullptr);
  ASSERT_FALSE(in_range.request->has_column_lists());
  ASSERT_FALSE(in_range.request->has_condition_expr());
  const auto hash_key_options = ASSERT_RESULT(HashKeyOptions::Decode(
      in_range.request->encoded_hash_keys(), schema, /* is_forward_scan= */ true));
  dockv::KeyEntryValues empty_components;
  const dockv::DocKey empty_key;
  DocPgsqlScanSpec spec(
      schema, rocksdb::kDefaultQueryId, SharedSmallArena(), {}, empty_components,
      nullptr /* condition */, permutation_hash, permutation_hash, empty_key,
      /* is_forward_scan= */ true, empty_key, empty_key, /* prefix_length= */ 0,
      &hash_key_options);
  ASSERT_NE(spec.options(), nullptr);
  ASSERT_EQ((*spec.options())[0].size(), 1U);
  ASSERT_EQ((*spec.options())[1].size(), 1U);

  // A base request without column_lists gives the same keys.
  ThreadSafeArena base_arena;
  const auto* base = NewHashColumnListBaseRequest(request, base_arena);
  ASSERT_FALSE(base->has_column_lists());
  const auto from_base = ASSERT_RESULT(ExpandHashColumnListChunk(
      schema, request, HashColumnListChunk(), chunk_arena, base));
  ASSERT_NE(from_base.request, nullptr);
  ASSERT_EQ(from_base.request->encoded_hash_keys().ShortDebugString(),
            in_range.request->encoded_hash_keys().ShortDebugString());
}

// prefix_length (DISTINCT) makes scan choices cover range columns that encoded_hash_keys does not
// constrain. The scan starts at its lower bound, so the bound needs a component for each of them.
TEST_F(ScanChoicesTest, HashColumnListsDistinctPrefix) {
  const Schema schema(
      {ColumnSchema("h", DataType::INT32, ColumnKind::HASH),
       ColumnSchema("r1", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
       ColumnSchema("r2", DataType::INT32, ColumnKind::RANGE_DESC_NULL_FIRST),
       ColumnSchema("r3", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST)},
      {10_ColId, 11_ColId, 12_ColId, 13_ColId});

  ThreadSafeArena arena;
  LWPgsqlReadRequestPB request(&arena);
  auto* list = request.mutable_column_lists()->add_column_list()->mutable_list_value();
  for (int32_t value : {1, 2}) {
    list->add_elems()->set_int32_value(value);
  }
  const auto expanded = ASSERT_RESULT(ExpandHashColumnListChunk(
      schema, request, HashColumnListChunk(), arena));
  ASSERT_NE(expanded.request, nullptr);
  ASSERT_EQ(HashColumnListChunkKeyCount(*expanded.request), 2U);
  const auto hash_key_options = ASSERT_RESULT(HashKeyOptions::Decode(
      expanded.request->encoded_hash_keys(), schema, /* is_forward_scan= */ true));

  dockv::KeyEntryValues empty_components;
  const DocKey empty_key;
  for (size_t prefix_length = 0; prefix_length <= schema.num_key_columns(); ++prefix_length) {
    SCOPED_TRACE(Format("prefix_length: $0", prefix_length));
    DocPgsqlScanSpec spec(
        schema, rocksdb::kDefaultQueryId, SharedSmallArena(), {}, empty_components,
        nullptr /* condition */, std::nullopt /* hash_code */, std::nullopt /* max_hash_code */,
        empty_key, /* is_forward_scan= */ true, empty_key, empty_key, prefix_length,
        &hash_key_options);
    InitializeScanChoicesInstance(schema, spec);
    ASSERT_TRUE(ASSERT_RESULT(SkipTargetsUpToLowerBound()));
  }
}

// A growing chunk stops after kHashColumnListVisitCap permutations even when few of them hash into
// the range, and the following chunks still find every permutation in the range.
TEST_F(ScanChoicesTest, HashColumnListsVisitCap) {
  const Schema schema(
      {ColumnSchema("h1", DataType::INT32, ColumnKind::HASH),
       ColumnSchema("h2", DataType::INT32, ColumnKind::HASH),
       ColumnSchema("r", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST)},
      {10_ColId, 11_ColId, 12_ColId});

  // 1100 x 1000 permutations, more than the visit cap.
  constexpr int kNumH1 = 1100;
  constexpr int kNumH2 = 1000;
  constexpr uint64_t kProduct = uint64_t{kNumH1} * kNumH2;
  static_assert(kProduct > kHashColumnListVisitCap);
  // A narrow hash range at the bottom of the hash space: about 16 / 65536 of the permutations fall
  // in it, far below the key budget.
  constexpr int32_t kHashLo = 0;
  constexpr int32_t kHashHi = 15;
  ThreadSafeArena arena;
  LWPgsqlReadRequestPB request(&arena);
  request.set_hash_code(kHashLo);
  request.set_max_hash_code(kHashHi);
  auto& column_lists = *request.mutable_column_lists();
  for (int size : {kNumH1, kNumH2}) {
    auto* list = column_lists.add_column_list()->mutable_list_value();
    for (int i = 0; i < size; ++i) {
      list->add_elems()->set_int32_value(i);
    }
  }

  size_t expected = 0;
  {
    const auto& h1_list = column_lists.column_list().front().list_value().elems();
    const auto& h2_list = column_lists.column_list().back().list_value().elems();
    std::vector<const LWQLValuePB*> values(2);
    for (const auto& v1 : h1_list) {
      values[0] = &v1;
      for (const auto& v2 : h2_list) {
        values[1] = &v2;
        expected += dockv::PartitionSchema::PgsqlHashCode(values) <= kHashHi;
      }
    }
  }
  ASSERT_GT(expected, 0U);

  size_t found = 0;
  HashColumnListChunk chunk;
  for (int num_chunks = 1;; ++num_chunks) {
    ThreadSafeArena chunk_arena;
    const auto expanded = ASSERT_RESULT(ExpandHashColumnListChunk(
        schema, request, chunk, chunk_arena));
    const auto& cursor = expanded.cursor;
    ASSERT_EQ(cursor.begin, chunk.begin);
    ASSERT_EQ(cursor.end, std::min(chunk.begin + kHashColumnListVisitCap, kProduct));
    if (expanded.request) {
      found += HashColumnListChunkKeyCount(*expanded.request);
    }
    if (cursor.exhausted) {
      ASSERT_EQ(num_chunks, 2);
      break;
    }
    chunk.begin = cursor.end;
  }
  ASSERT_EQ(found, expected);
}

// Malformed column_lists from the wire fail with InvalidArgument instead of being read as an empty
// or unconstrained scan.
TEST_F(ScanChoicesTest, HashColumnListsProduct) {
  ThreadSafeArena arena;
  const auto make_lists = [&arena](std::initializer_list<size_t> sizes) {
    auto* column_lists = arena.NewArenaObject<LWPgsqlHashColumnListsPB>();
    for (const auto size : sizes) {
      auto* list = column_lists->add_column_list()->mutable_list_value();
      for (size_t i = 0; i < size; ++i) {
        list->add_elems()->set_int32_value(narrow_cast<int32_t>(i));
      }
    }
    return column_lists;
  };
  // Result::status() requires ok() to be checked first in debug builds.
  const auto is_invalid_argument = [](Result<uint64_t> result) {
    return !result.ok() && result.status().IsInvalidArgument();
  };

  ASSERT_EQ(ASSERT_RESULT(HashColumnListsProduct(*make_lists({3, 4}), 2)), 12U);

  // No hash key columns, one list too few or too many, and an empty list.
  ASSERT_TRUE(is_invalid_argument(HashColumnListsProduct(*make_lists({3}), 0)));
  ASSERT_TRUE(is_invalid_argument(HashColumnListsProduct(*make_lists({3}), 2)));
  ASSERT_TRUE(is_invalid_argument(HashColumnListsProduct(*make_lists({3, 4, 5}), 2)));
  ASSERT_TRUE(is_invalid_argument(HashColumnListsProduct(*make_lists({3, 0}), 2)));

  // A product past uint64_t: 2^16 values in each of 4 columns would be 2^64. Build the lists by
  // reference to one value so the test stays small.
  auto* wide = arena.NewArenaObject<LWPgsqlHashColumnListsPB>();
  auto* shared_value = arena.NewArenaObject<LWQLValuePB>();
  shared_value->set_int32_value(1);
  for (int c = 0; c < 4; ++c) {
    auto* elems = wide->add_column_list()->mutable_list_value()->mutable_elems();
    for (int i = 0; i < (1 << 16); ++i) {
      elems->push_back_ref(shared_value);
    }
  }
  ASSERT_TRUE(is_invalid_argument(HashColumnListsProduct(*wide, 4)));
}

}  // namespace docdb
}  // namespace yb
