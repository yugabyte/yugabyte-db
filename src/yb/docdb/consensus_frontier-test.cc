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
#include <google/protobuf/any.pb.h>

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb.pb.h"
#include "yb/gutil/casts.h"
#include "yb/rocksdb/metadata.h"
#include "yb/util/status_log.h"
#include "yb/util/test_util.h"

namespace yb::docdb {

using storage::UpdateUserValueType;

class ConsensusFrontierTest : public YBTest {
};

namespace {

std::string PbToString(const ConsensusFrontierPB& pb) {
  google::protobuf::Any any;
  any.PackFrom(pb);
  ConsensusFrontier frontier;
  CHECK_OK(frontier.FromPB(any));
  return frontier.ToString();
}

static const HistoryCutoff kInvalidCutoffInformation =
    { HybridTime::kInvalid, HybridTime::kInvalid };

}  // anonymous namespace

TEST_F(ConsensusFrontierTest, TestUpdates) {
  {
    ConsensusFrontier frontier;
    EXPECT_TRUE(frontier.Equals(frontier));
    EXPECT_EQ("{ op_id: 0.0 hybrid_time: <invalid> }", frontier.ToString());
    EXPECT_TRUE(frontier.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_TRUE(frontier.IsUpdateValid(frontier, UpdateUserValueType::kSmallest));

    ConsensusFrontier opid1{{0, 1}, HybridTime::kInvalid, kInvalidCutoffInformation};
    EXPECT_TRUE(frontier.IsUpdateValid(opid1, UpdateUserValueType::kLargest));
  }

  {
    ConsensusFrontier frontier{{1, 1}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
    EXPECT_EQ(
        "{ op_id: 1.1 hybrid_time: { physical: 1000 } "
        "history_cutoff: { cotables_cutoff_ht: { physical: 500 } "
        "primary_cutoff_ht: { physical: 500 } } }",
        frontier.ToString());
    ConsensusFrontier higher_idx{{1, 2}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
    ConsensusFrontier higher_ht{{1, 1}, 1001_usec_ht, { 500_usec_ht, 500_usec_ht }};
    ConsensusFrontier higher_cutoff{{1, 1}, 1000_usec_ht, { 501_usec_ht, 500_usec_ht }};
    ConsensusFrontier higher_idx_lower_ht{{1, 2}, 999_usec_ht, { 500_usec_ht, 500_usec_ht }};

    EXPECT_TRUE(higher_idx.Dominates(frontier, UpdateUserValueType::kLargest));
    EXPECT_TRUE(higher_ht.Dominates(frontier, UpdateUserValueType::kLargest));
    EXPECT_TRUE(higher_cutoff.Dominates(frontier, UpdateUserValueType::kLargest));
    EXPECT_FALSE(higher_idx.Dominates(frontier, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(higher_ht.Dominates(frontier, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(higher_cutoff.Dominates(frontier, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(frontier.Dominates(higher_idx, UpdateUserValueType::kLargest));
    EXPECT_FALSE(frontier.Dominates(higher_ht, UpdateUserValueType::kLargest));
    EXPECT_FALSE(frontier.Dominates(higher_cutoff, UpdateUserValueType::kLargest));
    EXPECT_TRUE(frontier.Dominates(higher_idx, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(frontier.Dominates(higher_ht, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(frontier.Dominates(higher_cutoff, UpdateUserValueType::kSmallest));

    // frontier and higher_idx_lower_ht are "incomparable" according to the "dominates" ordering.
    EXPECT_FALSE(frontier.Dominates(higher_idx_lower_ht, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(frontier.Dominates(higher_idx_lower_ht, UpdateUserValueType::kLargest));
    EXPECT_FALSE(higher_idx_lower_ht.Dominates(frontier, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(higher_idx_lower_ht.Dominates(frontier, UpdateUserValueType::kLargest));

    EXPECT_TRUE(frontier.IsUpdateValid(higher_idx, UpdateUserValueType::kLargest));
    EXPECT_TRUE(frontier.IsUpdateValid(higher_ht, UpdateUserValueType::kLargest));
    EXPECT_FALSE(higher_idx.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_FALSE(higher_ht.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_FALSE(frontier.IsUpdateValid(higher_idx, UpdateUserValueType::kSmallest));
    EXPECT_FALSE(frontier.IsUpdateValid(higher_ht, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(higher_idx.IsUpdateValid(frontier, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(higher_ht.IsUpdateValid(frontier, UpdateUserValueType::kSmallest));

    EXPECT_FALSE(higher_idx_lower_ht.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_FALSE(frontier.IsUpdateValid(higher_idx_lower_ht, UpdateUserValueType::kSmallest));

    // It is OK if a later compaction runs at a lower history_cutoff.
    EXPECT_TRUE(frontier.IsUpdateValid(higher_cutoff, UpdateUserValueType::kLargest));
    EXPECT_TRUE(frontier.IsUpdateValid(higher_cutoff, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(higher_cutoff.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_TRUE(higher_cutoff.IsUpdateValid(frontier, UpdateUserValueType::kSmallest));

    // Zero OpId should be considered as an undefined value, not causing any errors.
    ConsensusFrontier zero_op_id{{0, 0}, HybridTime::kInvalid, kInvalidCutoffInformation};
    EXPECT_TRUE(frontier.IsUpdateValid(zero_op_id, UpdateUserValueType::kLargest));
    EXPECT_TRUE(frontier.IsUpdateValid(zero_op_id, UpdateUserValueType::kSmallest));
    EXPECT_TRUE(zero_op_id.IsUpdateValid(frontier, UpdateUserValueType::kLargest));
    EXPECT_TRUE(zero_op_id.IsUpdateValid(frontier, UpdateUserValueType::kSmallest));
  }

  ConsensusFrontierPB pb;
  pb.mutable_op_id()->set_term(0);
  pb.mutable_op_id()->set_index(0);
  EXPECT_EQ(
      PbToString(pb),
      "{ op_id: 0.0 hybrid_time: <min> }");

  pb.mutable_op_id()->set_term(2);
  pb.mutable_op_id()->set_index(3);
  EXPECT_EQ(
      PbToString(pb),
      "{ op_id: 2.3 hybrid_time: <min> }");

  pb.set_hybrid_time(100000);
  EXPECT_EQ(
      PbToString(pb),
      "{ op_id: 2.3 hybrid_time: { physical: 24 logical: 1696 } }");

  pb.set_primary_cutoff_ht(200000);
  EXPECT_EQ(
      PbToString(pb),
      "{ op_id: 2.3 hybrid_time: { physical: 24 logical: 1696 } "
      "history_cutoff: { cotables_cutoff_ht: <invalid> "
      "primary_cutoff_ht: { physical: 48 logical: 3392 } } }");

  pb.set_cotables_cutoff_ht(200000);
  EXPECT_EQ(
      PbToString(pb),
      "{ op_id: 2.3 hybrid_time: { physical: 24 logical: 1696 } "
      "history_cutoff: { cotables_cutoff_ht: { physical: 48 logical: 3392 } "
      "primary_cutoff_ht: { physical: 48 logical: 3392 } } }");
}

TEST_F(ConsensusFrontierTest, TestUpdateExpirationTime) {
  const HybridTime smallHT = 1000_usec_ht;
  const HybridTime largeHT = 2000_usec_ht;
  const HybridTime maxHT = HybridTime::kMax;

  // Three frontiers with the same op_id, ht, and history_cuttoff,
  // but different expiration times.
  ConsensusFrontier noExpiry{{1, 1}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
  EXPECT_EQ(noExpiry.max_value_level_ttl_expiration_time(), HybridTime::kInvalid);

  ConsensusFrontier smallExpiry{{1, 1}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
  smallExpiry.set_max_value_level_ttl_expiration_time(smallHT);
  EXPECT_EQ(smallExpiry.max_value_level_ttl_expiration_time(), smallHT);

  ConsensusFrontier largeExpiry{{1, 1}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
  largeExpiry.set_max_value_level_ttl_expiration_time(largeHT);
  EXPECT_EQ(largeExpiry.max_value_level_ttl_expiration_time(), largeHT);

  ConsensusFrontier maxExpiry{{1, 1}, 1000_usec_ht, { 500_usec_ht, 500_usec_ht }};
  maxExpiry.set_max_value_level_ttl_expiration_time(maxHT);
  EXPECT_EQ(maxExpiry.max_value_level_ttl_expiration_time(), maxHT);

  // Update no expiration frontier with another invalid expiration.
  auto expiryClone = noExpiry.Clone();
  ConsensusFrontier noExpiry2 = {{2, 2}, 2000_usec_ht, { 1000_usec_ht, 1000_usec_ht }};
  expiryClone->Update(noExpiry2, UpdateUserValueType::kLargest);
  auto consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), HybridTime::kInvalid);

  // Update frontier with no expiration with one with an expiration.
  expiryClone->Update(smallExpiry, UpdateUserValueType::kLargest);
  consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), smallHT);

  // Update same frontier with a larger expiration
  expiryClone->Update(largeExpiry, UpdateUserValueType::kLargest);
  consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), largeHT);

  // Try to update same frontier with the smaller expiration. Should keep the higher expiration.
  expiryClone->Update(smallExpiry, UpdateUserValueType::kLargest);
  consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), largeHT);

  // Update with the maximum expiration.
  expiryClone->Update(maxExpiry, UpdateUserValueType::kLargest);
  consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), maxHT);

  // Update with another invalid expiration time.
  expiryClone->Update(noExpiry2, UpdateUserValueType::kLargest);
  consensusClone = down_cast<ConsensusFrontier&>(*expiryClone);
  EXPECT_EQ(consensusClone.max_value_level_ttl_expiration_time(), maxHT);
}

TEST_F(ConsensusFrontierTest, SplitGenerationAndMinChunkSerialNo) {
  ConsensusFrontierPB legacy_pb;
  google::protobuf::Any legacy_any;
  legacy_any.PackFrom(legacy_pb);
  ConsensusFrontier legacy;
  ASSERT_OK(legacy.FromPB(legacy_any));
  ASSERT_EQ(legacy.split_generation(), 0);
  ASSERT_EQ(legacy.split_min_chunk_serial_no(), 0);

  ConsensusFrontier frontier;
  frontier.SetSplitGeneration(3);
  frontier.SetSplitMinChunkSerialNo(10);
  google::protobuf::Any any;
  frontier.ToPB(&any);
  ConsensusFrontier restored;
  ASSERT_OK(restored.FromPB(any));
  ASSERT_EQ(restored.split_generation(), 3);
  ASSERT_EQ(restored.split_min_chunk_serial_no(), 10);

  ConsensusFrontier newer;
  newer.SetSplitGeneration(5);
  newer.SetSplitMinChunkSerialNo(20);
  restored.Update(newer, UpdateUserValueType::kLargest);
  ASSERT_EQ(restored.split_generation(), 5);
  ASSERT_EQ(restored.split_min_chunk_serial_no(), 20);
  restored.Update(frontier, UpdateUserValueType::kLargest);
  ASSERT_EQ(restored.split_generation(), 5);
  ASSERT_EQ(restored.split_min_chunk_serial_no(), 20);

  // Zero rhs must not clear already stamped values.
  ConsensusFrontier unset;
  restored.Update(unset, UpdateUserValueType::kLargest);
  ASSERT_EQ(restored.split_generation(), 5);
  ASSERT_EQ(restored.split_min_chunk_serial_no(), 20);
}

// A vector index merges the records of a chunk in insert order. A merge that sees the first record
// and the tombstone of a transaction erases it, otherwise the tombstone stays.
TEST_F(ConsensusFrontierTest, LargeApplyMerge) {
  const auto txn_id = TransactionId::GenerateRandom();
  const OpId apply_op_id(1, 10);
  auto make = [&](LargeApplyProgress progress) {
    ConsensusFrontier frontier(apply_op_id, 1000_usec_ht, kInvalidCutoffInformation);
    frontier.UpdateLargeApply(txn_id, progress);
    return frontier;
  };
  auto record = [&](LargeApplyPartPB part, std::string key, IntraTxnWriteId write_id) {
    return make(LargeApplyProgress {
      .part = part,
      .state = ApplyStateWithCommitInfo {
        .state = { .key = std::move(key), .write_id = write_id, .aborted = {} },
        .commit_ht = 900_usec_ht,
        .apply_op_id = apply_op_id,
        .log_ht = 950_usec_ht,
      },
    });
  };
  auto merge = [](const std::vector<const ConsensusFrontier*>& frontiers) {
    ConsensusFrontier result;
    for (const auto* frontier : frontiers) {
      result.Update(*frontier, UpdateUserValueType::kLargest);
    }
    return result;
  };
  const auto first = record(LARGE_APPLY_START, "b", 3);
  const auto middle = record(LARGE_APPLY_MIDDLE, "d", 7);
  const auto tombstone = record(LARGE_APPLY_END, "", 0);

  // All records in one chunk.
  ASSERT_TRUE(merge({&first, &middle, &tombstone}).large_applies().empty());

  // The first records in a chunk, the tombstone in a later one.
  const auto earlier = merge({&first, &middle});
  ASSERT_EQ(earlier.large_applies().size(), 1);
  const auto& progress = earlier.large_applies().at(txn_id);
  ASSERT_EQ(progress.part, LARGE_APPLY_START);
  ASSERT_EQ(progress.state.state.key, "d");
  ASSERT_EQ(progress.state.state.write_id, 7);
  ASSERT_EQ(progress.state.commit_ht, 900_usec_ht);
  const auto later = merge({&tombstone});
  ASSERT_EQ(later.large_applies().size(), 1);
  ASSERT_EQ(later.large_applies().at(txn_id).part, LARGE_APPLY_END);

  // A merge of both chunks, by a compaction or on load, erases the transaction in either order.
  ASSERT_TRUE(merge({&earlier, &later}).large_applies().empty());
  ASSERT_TRUE(merge({&later, &earlier}).large_applies().empty());

  // Without the first record, e.g. in a chunk of an apply resumed after a restart, the tombstone
  // stays.
  const auto resumed = merge({&middle, &tombstone});
  ASSERT_TRUE(resumed.Equals(later));

  // Both kinds of entries survive serialization.
  google::protobuf::Any any;
  ConsensusFrontier restored;
  for (const auto* frontier : {&earlier, &later}) {
    frontier->ToPB(&any);
    ASSERT_OK(restored.FromPB(any));
    ASSERT_TRUE(restored.Equals(*frontier));
  }
}

}  // namespace yb::docdb
