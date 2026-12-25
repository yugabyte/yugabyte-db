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

#include <type_traits>

#include "yb/common/schema.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/docdb_filter_policy.h"
#include "yb/docdb/docdb_rocksdb_util.h"

#include "yb/dockv/doc_key.h"
#include "yb/rocksdb/table.h"

#include "yb/util/enum_parse.h"
#include "yb/util/result.h"
#include "yb/util/test_util.h"

DECLARE_int32(num_cpus);
DECLARE_int32(rocksdb_max_background_flushes);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(use_docdb_aware_bloom_filter);
DECLARE_bool(ysql_yb_enable_prefix_columns_bloom_filter);
DECLARE_int32(rocksdb_base_background_compactions);
DECLARE_int32(rocksdb_max_background_compactions);
DECLARE_int32(priority_thread_pool_size);
DECLARE_int32(block_restart_interval);
DECLARE_int32(index_block_restart_interval);
DECLARE_int64(rocksdb_compact_flush_rate_limit_bytes_per_sec);
DECLARE_string(rocksdb_compact_flush_rate_limit_sharing_mode);

namespace yb {
namespace docdb {

class DocDBRocksDBUtilTest : public YBTest {};

TEST_F(DocDBRocksDBUtilTest, CaseInsensitiveCompressionType) {
  rocksdb::CompressionType got_compression_type =
      CHECK_RESULT(TEST_GetConfiguredCompressionType("snappy"));

  ASSERT_EQ(got_compression_type, rocksdb::kSnappyCompression);

  got_compression_type = CHECK_RESULT(TEST_GetConfiguredCompressionType("SNappy"));
  ASSERT_EQ(got_compression_type, rocksdb::kSnappyCompression);
  got_compression_type = CHECK_RESULT(TEST_GetConfiguredCompressionType("snaPPy"));
  ASSERT_EQ(got_compression_type, rocksdb::kSnappyCompression);

  ASSERT_NOK(TEST_GetConfiguredCompressionType("snappy-"));

  got_compression_type = CHECK_RESULT(TEST_GetConfiguredCompressionType("Lz4"));
  ASSERT_EQ(got_compression_type, rocksdb::kLZ4Compression);

  got_compression_type = CHECK_RESULT(TEST_GetConfiguredCompressionType("zLiB"));
  ASSERT_EQ(got_compression_type, rocksdb::kZlibCompression);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundFlushesDefault) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 16;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_flushes, 3);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundFlushesDefaultLimit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 32;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_flushes, 4);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundFlushesCompactionsDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_background_flushes) = 10;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_flushes, 10);
}

TEST_F(DocDBRocksDBUtilTest, BaseBackgroundCompactionsDefault) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_background_compactions) = 10;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.base_background_compactions, 10);
}

TEST_F(DocDBRocksDBUtilTest, BaseBackgroundCompactionsDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.base_background_compactions, -1);
}

TEST_F(DocDBRocksDBUtilTest, BaseBackgroundCompactionsExplicit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_base_background_compactions) = 23;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.base_background_compactions, 23);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundCompactionsDefault) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 12;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_compactions, 3);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundCompactionsDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_compactions, 1);
}

TEST_F(DocDBRocksDBUtilTest, MaxBackgroundCompactionsExplicit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_background_compactions) = 23;
  auto options = TEST_AutoInitFromRocksDBFlags();
  CHECK_EQ(options.max_background_compactions, 23);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeDefaultLowCpus) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 3;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 1);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeDefaultFewCpus) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 5;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 2);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeDefaultManyCpus) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 10;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 4);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeTakesExplicitSetting) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_priority_thread_pool_size) = 16;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 16);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeTakesMaxBackgroundCompaction) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_background_compactions) = 4;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 4);
}

TEST_F(DocDBRocksDBUtilTest, PriorityThreadPoolSizeCompactionDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
  CHECK_EQ(GetGlobalRocksDBPriorityThreadPoolSize(), 1);
}

TEST_F(DocDBRocksDBUtilTest, MinBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_block_restart_interval) = 0;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.block_restart_interval, 16);
}

TEST_F(DocDBRocksDBUtilTest, MaxBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_block_restart_interval) = 512;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.block_restart_interval, 256);
}

TEST_F(DocDBRocksDBUtilTest, ValidBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_block_restart_interval) = 8;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.block_restart_interval, 8);
}

TEST_F(DocDBRocksDBUtilTest, DefaultBlockRestartInterval) {
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.block_restart_interval, 16);
}

TEST_F(DocDBRocksDBUtilTest, MinIndexBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_index_block_restart_interval) = 0;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.index_block_restart_interval, 1);
}

TEST_F(DocDBRocksDBUtilTest, MaxIndexBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_index_block_restart_interval) = 512;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.index_block_restart_interval, 256);
}

TEST_F(DocDBRocksDBUtilTest, ValidIndexBlockRestartInterval) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_index_block_restart_interval) = 8;
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.index_block_restart_interval, 8);
}

TEST_F(DocDBRocksDBUtilTest, DefaultIndexBlockRestartInterval) {
  auto blockBasedOptions = TEST_AutoInitFromRocksDbTableFlags();
  CHECK_EQ(blockBasedOptions.index_block_restart_interval, 1);
}

TEST_F(DocDBRocksDBUtilTest, RocksDBRateLimiter) {
  // Check `ParseEnumInsensitive<RateLimiterSharingMode>`
  {
    using Ret = Result<RateLimiterSharingMode>;
    using State = std::tuple<std::string, Ret>;
    State states[] {
      std::make_tuple(ToString(RateLimiterSharingMode::NONE),
                      Ret(RateLimiterSharingMode::NONE)),
      std::make_tuple(ToString(RateLimiterSharingMode::TSERVER),
                      Ret(RateLimiterSharingMode::TSERVER)),
      std::make_tuple("none", Ret(RateLimiterSharingMode::NONE)),
      std::make_tuple("nOnE", Ret(RateLimiterSharingMode::NONE)),
      std::make_tuple("tserver", Ret(RateLimiterSharingMode::TSERVER)),
      std::make_tuple("TServeR", Ret(RateLimiterSharingMode::TSERVER)),
      std::make_tuple("",
                      Ret(STATUS(InvalidArgument,
                                 "yb::docdb::RateLimiterSharingMode invalid value: "))),
      std::make_tuple("none-",
                      Ret(STATUS(InvalidArgument,
                                 "yb::docdb::RateLimiterSharingMode invalid value: none-"))),
      std::make_tuple("t_server",
                      Ret(STATUS(InvalidArgument,
                                 "yb::docdb::RateLimiterSharingMode invalid value: t_server")))
    };

    for (const auto& s : states) {
      auto pr = ParseEnumInsensitive<RateLimiterSharingMode>(std::get<std::string>(s));
      ASSERT_EQ(pr.ok(), std::get<Ret>(s).ok());
      if (pr.ok()) {
        ASSERT_EQ(*pr, *std::get<Ret>(s));
      } else {
        ASSERT_EQ(pr.status().ToString(false, true),
                  std::get<Ret>(s).status().ToString(false, true));
      }
    }
  }

  // Check `GetRocksDBRateLimiterSharingMode`
  {
    for (auto mode : RateLimiterSharingModeList()) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_compact_flush_rate_limit_sharing_mode) =
          ToString(mode);
      ASSERT_EQ(mode, GetRocksDBRateLimiterSharingMode());
    }

    // Check zero bps case
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec) = 0;
    auto util_limiter = CreateRocksDBRateLimiter();
    ASSERT_EQ(util_limiter.get(), nullptr);

    // Check non-zero case, should be same to direct call to `rocksdb::NewGenericRateLimiter`
    constexpr int64_t kBPS = 64_MB;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec) = kBPS;
    std::shared_ptr<rocksdb::RateLimiter> raw_limiter(rocksdb::NewGenericRateLimiter(kBPS));
    ASSERT_ONLY_NOTNULL(raw_limiter.get());
    util_limiter = CreateRocksDBRateLimiter();
    ASSERT_ONLY_NOTNULL(util_limiter.get());
    ASSERT_EQ(util_limiter->GetSingleBurstBytes(), raw_limiter->GetSingleBurstBytes());

    // Decrease bytes per sec
    constexpr auto kFactor = 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec)
      = kBPS / kFactor;
    ASSERT_ONLY_NOTNULL(raw_limiter.get());
    util_limiter = CreateRocksDBRateLimiter();
    ASSERT_ONLY_NOTNULL(util_limiter.get());
    ASSERT_EQ(util_limiter->GetSingleBurstBytes(), raw_limiter->GetSingleBurstBytes() / kFactor);
  }
}

namespace {

dockv::KeyBytes RangeKey(std::initializer_list<int32_t> values, bool highest = false) {
  dockv::KeyEntryValues components;
  for (auto v : values) {
    components.push_back(dockv::KeyEntryValue::Int32(v));
  }
  if (highest) {
    components.push_back(dockv::KeyEntryValue(dockv::KeyEntryType::kHighest));
  }
  return dockv::DocKey(std::move(components)).Encode();
}

// Same as UserKeyForFilter::Prefix(): doesn't include the range group's end marker.
std::string Cut(std::initializer_list<int32_t> values) {
  auto encoded = RangeKey(values).ToStringBuffer();
  encoded.pop_back();
  return encoded;
}

Schema RangeSchema(std::optional<uint32_t> value) {
  std::vector<ColumnSchema> columns;
  for (int i = 0; i != 4; ++i) {
    columns.emplace_back(Format("k$0", i), DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST);
  }
  columns.emplace_back("v", DataType::INT32);
  TableProperties properties;
  if (value) {
    properties.SetBloomFilterPrefixColumns(*value);
  }
  std::vector<ColumnId> ids;
  for (size_t i = 0; i != columns.size(); ++i) {
    ids.emplace_back(narrow_cast<int32_t>(10 + i));
  }
  return Schema(columns, ids, properties);
}

std::string Describe(const BloomFilterOptions& options) {
  return Format("$0 $1 $2", options.mode(), options.policy_groups(),
                Slice(options.user_key_for_filter()).ToDebugHexString());
}

std::string Expect(
    BloomFilterMode mode, BloomFilterPolicyGroups policy_groups, Slice key = Slice()) {
  return Format("$0 $1 $2", mode, policy_groups, key.ToDebugHexString());
}

} // namespace

TEST_F(DocDBRocksDBUtilTest, BloomFilterPolicyGroups) {
  const BloomFilterPolicyGroups kUpToV3 = BloomFilterPolicyGroup::kUpToV3;
  const auto kAll = BloomFilterPolicyGroup::kUpToV3 | BloomFilterPolicyGroup::kPrefixColumns;
  auto policy_groups = [](
      const Schema& schema, TableType table_type = TableType::PGSQL_TABLE_TYPE) {
    return DocReadContext::TEST_Create(schema, table_type).GetEnabledBloomFilterPolicyGroups();
  };
  const std::vector<std::optional<uint32_t>> values = {std::nullopt, 0, 3, 5};
  // The flag off.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = false;
  for (const auto& value : values) {
    ASSERT_EQ(policy_groups(RangeSchema(value)), kUpToV3) << AsString(value);
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = true;
  // Tables without a value, or with a value out of range, stay on the old code.
  for (const auto& value : values) {
    ASSERT_EQ(policy_groups(RangeSchema(value)), value == 3 ? kAll : kUpToV3) << AsString(value);
  }
  for (const auto& value : values) {
    // Not a YSQL table, a colocation id, a cotable id.
    ASSERT_EQ(policy_groups(RangeSchema(value), TableType::YQL_TABLE_TYPE), kUpToV3)
        << AsString(value);
    auto colocated = RangeSchema(value);
    colocated.set_colocation_id(16385);
    ASSERT_EQ(policy_groups(colocated), kUpToV3) << AsString(value);
    auto cotable = RangeSchema(value);
    cotable.set_cotable_id(Uuid::Generate());
    ASSERT_EQ(policy_groups(cotable), kUpToV3) << AsString(value);
  }
  // With bloom filters off for every table.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
  for (const auto& value : values) {
    ASSERT_EQ(policy_groups(RangeSchema(value)), kUpToV3) << AsString(value);
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = false;
}

// Code can't pass a key that is only safe for some bloom filters, or a raw slice, as
// UserKeyForFilter.
static_assert(!std::is_constructible_v<UserKeyForFilter, UserKeyForUpToV3Filter>);
static_assert(!std::is_constructible_v<UserKeyForFilter, Slice>);

TEST_F(DocDBRocksDBUtilTest, FilterKeys) {
  const auto row = RangeKey({1, 2, 3, 4});
  ASSERT_EQ(UserKeyForFilter::WholeKey(row.AsSlice()).AsSlice(), row.AsSlice());

  // A prefix never includes the range group's end marker.
  ASSERT_EQ(ASSERT_RESULT(UserKeyForFilter::Prefix(row.AsSlice(), 2)).AsSlice().ToBuffer(),
            Cut({1, 2}));
  ASSERT_EQ(ASSERT_RESULT(UserKeyForFilter::Prefix(row.AsSlice(), 4)).AsSlice().ToBuffer(),
            Cut({1, 2, 3, 4}));
  // A prefix that ends at the last hash column includes the hash group's end marker.
  dockv::DocKey hashed(0x1234, dockv::KeyEntryValues{
      dockv::KeyEntryValue::Int32(1), dockv::KeyEntryValue::Int32(2)},
      dockv::KeyEntryValues{dockv::KeyEntryValue::Int32(3)});
  const auto hashed_encoded = hashed.Encode();
  dockv::DocKey hash_group_only(0x1234, dockv::KeyEntryValues{
      dockv::KeyEntryValue::Int32(1), dockv::KeyEntryValue::Int32(2)}, {});
  auto expected = hash_group_only.Encode().ToStringBuffer();
  expected.pop_back();
  ASSERT_EQ(expected.back(), dockv::KeyEntryTypeAsChar::kGroupEnd);
  ASSERT_EQ(ASSERT_RESULT(UserKeyForFilter::Prefix(hashed_encoded.AsSlice(), 2))
                .AsSlice().ToBuffer(), expected);
  auto expected3 = hashed_encoded.ToStringBuffer();
  expected3.pop_back();
  ASSERT_EQ(ASSERT_RESULT(UserKeyForFilter::Prefix(hashed_encoded.AsSlice(), 3))
                .AsSlice().ToBuffer(), expected3);
  ASSERT_NOK(UserKeyForFilter::Prefix(hashed_encoded.AsSlice(), 4));
  // Only a part of the hash columns.
  ASSERT_NOK(UserKeyForFilter::Prefix(hashed_encoded.AsSlice(), 1));
  // No columns.
  ASSERT_NOK(UserKeyForFilter::Prefix(row.AsSlice(), 0));
  ASSERT_NOK(UserKeyForFilter::Prefix(hashed_encoded.AsSlice(), 0));
}

TEST_F(DocDBRocksDBUtilTest, BloomFilterOptionsWithoutScanChoices) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = true;
  const auto with_value = DocReadContext::TEST_Create(RangeSchema(3), TableType::PGSQL_TABLE_TYPE);
  const auto kAll = BloomFilterPolicyGroup::kUpToV3 | BloomFilterPolicyGroup::kPrefixColumns;
  auto make = [](const DocReadContext& context, const dockv::KeyBytes& lower,
                 const dockv::KeyBytes& upper, bool batched) {
    return Describe(CHECK_RESULT(BloomFilterOptions::Make(
        context, lower.AsSlice(), upper.AsSlice(), AllowVariableBloomFilter(batched),
        context.GetEnabledBloomFilterPolicyGroups())));
  };
  // The rows can differ in key columns that bloom filters cover, so we should check the key of each
  // row.
  ASSERT_EQ(make(with_value, RangeKey({1, 2, 3, 4}), RangeKey({2, 5, 3, 4}, true), true),
            Expect(BloomFilterMode::kVariable, kAll));
  ASSERT_EQ(make(with_value, RangeKey({1, 2, 3, 4}), RangeKey({1, 5, 3, 4}, true), true),
            Expect(BloomFilterMode::kVariable, kAll, Cut({1})));
  ASSERT_EQ(make(with_value, RangeKey({1, 2, 3, 4}), RangeKey({1, 2, 3, 9}, true), true),
            Expect(BloomFilterMode::kVariable, kAll, Cut({1, 2, 3})));
  // One row: fixed.
  ASSERT_EQ(make(with_value, RangeKey({1, 2, 3, 4}), RangeKey({1, 2, 3, 4}, true), true),
            Expect(BloomFilterMode::kFixed, kAll, Cut({1, 2, 3, 4})));
  // Not a batched fetch.
  ASSERT_EQ(make(with_value, RangeKey({1, 2}), RangeKey({1, 2}, true), false),
            Expect(BloomFilterMode::kFixed, kAll, Cut({1, 2})));
  ASSERT_EQ(make(with_value, RangeKey({1}), RangeKey({2}, true), false),
            Expect(BloomFilterMode::kInactive, BloomFilterPolicyGroup::kUpToV3));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = false;
}

// Make sure that turning the flag off restores the old behavior.
TEST_F(DocDBRocksDBUtilTest, BloomFilterOptionsForUpToV3SameAsBefore) {
  const BloomFilterPolicyGroups kUpToV3 = BloomFilterPolicyGroup::kUpToV3;
  const auto lowest = dockv::KeyEntryValue(dockv::KeyEntryType::kLowest);
  const auto highest = dockv::KeyEntryValue(dockv::KeyEntryType::kHighest);
  auto ints = [](std::initializer_list<int32_t> values) {
    dockv::KeyEntryValues result;
    for (auto v : values) {
      result.push_back(dockv::KeyEntryValue::Int32(v));
    }
    return result;
  };
  auto range_key = [](dockv::KeyEntryValues range, ColocationId colocation = kColocationIdNotSet) {
    if (colocation == kColocationIdNotSet) {
      return dockv::DocKey(std::move(range)).Encode();
    }
    dockv::DocKey key(colocation);
    key.range_group() = std::move(range);
    return key.Encode();
  };
  auto hash_key = [](DocKeyHash hash, dockv::KeyEntryValues hashed, dockv::KeyEntryValues range) {
    return dockv::DocKey(hash, std::move(hashed), std::move(range)).Encode();
  };
  auto with = [&](dockv::KeyEntryValues values, const dockv::KeyEntryValue& extra) {
    values.push_back(extra);
    return values;
  };
  const dockv::KeyBytes none;
  const std::vector<std::pair<dockv::KeyBytes, dockv::KeyBytes>> bounds = {
      {range_key(ints({1, 2, 3, 4})), range_key(with(ints({1, 2, 3, 4}), highest))},
      {range_key(ints({1, 2, 3})), range_key(with(ints({1, 2, 9}), highest))},
      {range_key(ints({1, 2})), range_key(with(ints({1, 5}), highest))},
      {range_key(ints({1})), range_key(with(ints({2}), highest))},
      {range_key({lowest}), range_key({highest})},
      {range_key(with(ints({1}), lowest)), range_key(with(ints({1}), highest))},
      {none, range_key(with(ints({1}), highest))},
      {range_key(ints({1, 2})), none},
      {none, none},
      {range_key(ints({1, 2, 3}), 16385), range_key(with(ints({1, 2, 3}), highest), 16385)},
      {range_key(ints({1, 2}), 16385), range_key(with(ints({1, 5}), highest), 16385)},
      {hash_key(0x1234, ints({1, 2}), ints({3})), hash_key(0x1234, ints({1, 2}), {highest})},
      {hash_key(0x1234, ints({1, 2}), ints({3})), hash_key(0x1235, ints({1, 2}), {highest})},
      {hash_key(0x1234, ints({1, 2}), ints({3})), hash_key(0x1234, ints({1, 3}), {highest})},
      {hash_key(0x1234, {lowest}, {}), hash_key(0x1234, {highest}, {})},
  };
  for (const auto& schema : {RangeSchema(3), RangeSchema(std::nullopt)}) {
    const auto context = DocReadContext::TEST_Create(schema, TableType::PGSQL_TABLE_TYPE);
    for (const auto& [lower, upper] : bounds) {
      for (bool allow_variable : {false, true}) {
        std::string expected;
        auto equal = lower.empty()
            ? Result<bool>(false)
            : dockv::HashedOrFirstRangeComponentsExistAndEqual(lower.AsSlice(), upper.AsSlice());
        if (!equal.ok()) {
          expected = "error";
        } else if (*equal) {
          expected = Expect(BloomFilterMode::kFixed, kUpToV3, lower.AsSlice());
        } else {
          expected = Expect(
              allow_variable ? BloomFilterMode::kVariable : BloomFilterMode::kInactive, kUpToV3);
        }
        auto options = BloomFilterOptions::Make(
            context, lower.AsSlice(), upper.AsSlice(), AllowVariableBloomFilter(allow_variable),
            kUpToV3);
        ASSERT_EQ(options.ok() ? Describe(*options) : "error", expected)
            << "lower: " << lower.AsSlice().ToDebugHexString()
            << ", upper: " << upper.AsSlice().ToDebugHexString()
            << ", allow_variable: " << allow_variable;
      }
    }
  }
}

}  // namespace docdb
}  // namespace yb
