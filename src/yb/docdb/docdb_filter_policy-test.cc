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

#include <limits>
#include <set>
#include <string>
#include <vector>

#include "yb/common/schema.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/value_type.h"

#include "yb/docdb/docdb_filter_policy.h"
#include "yb/docdb/docdb_rocksdb_util.h"

#include "yb/rocksdb/db/dbformat.h"
#include "yb/rocksdb/db/table_properties_collector.h"
#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/table.h"
#include "yb/rocksdb/table/block_based_table_factory.h"
#include "yb/rocksdb/table/block_based_table_reader.h"
#include "yb/rocksdb/table/table_builder.h"
#include "yb/rocksdb/util/file_reader_writer.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tablet/tablet_options.h"

#include "yb/util/env.h"
#include "yb/util/size_literals.h"
#include "yb/util/test_util.h"

using rocksdb::FilterBitsBuilder;
using rocksdb::FilterBitsReader;

DECLARE_int64(db_filter_block_size_bytes);

using namespace yb::size_literals;

namespace yb::docdb {

class DocDBFilterPolicyTest : public YBTest {
};

std::string EncodeSubDocKey(const std::string& hash_key,
    const std::string& range_key, const std::string& sub_key, uint64_t time) {
  dockv::DocKey dk(0, dockv::MakeKeyEntryValues(hash_key), dockv::MakeKeyEntryValues(range_key));
  return dockv::SubDocKey(
      dk, dockv::KeyEntryValue(sub_key), HybridTime::FromMicros(time)).Encode().ToStringBuffer();
}

std::string EncodeSimpleSubDocKey(const std::string& hash_key) {
  return EncodeSubDocKey(hash_key, "range_key", "sub_key", 12345L);
}

std::string EncodeSimpleSubDocKeyWithDifferentNonHashPart(const std::string& hash_key) {
  return EncodeSubDocKey(hash_key, "another_range_key", "another_sub_key", 55555L);
}

TEST_F(DocDBFilterPolicyTest, TestKeyMatching) {
  DocDbAwareV2FilterPolicy policy(rocksdb::FilterPolicy::kDefaultFixedSizeFilterBits, nullptr);
  std::string keys[] = { "foo", "bar", "test" };
  std::string absent_key = "fake";

  std::unique_ptr<FilterBitsBuilder> builder(policy.GetFilterBitsBuilder());
  ASSERT_NE(builder, nullptr);
  // Policy supports GetFilterBitsBuilder/Reader interface (see description in filter_policy.h) -
  // lets test it.
  for (const auto& key : keys) {
    builder->AddKey(policy.GetKeyTransformer()->Transform(EncodeSimpleSubDocKey(key)));
  }
  std::unique_ptr<const char[]> buf;
  rocksdb::Slice filter = builder->Finish(&buf);

  std::unique_ptr<FilterBitsReader> reader(policy.GetFilterBitsReader(filter));

  auto may_match = [&](const std::string& sub_doc_key_str) {
    return reader->MayMatch(policy.GetKeyTransformer()->Transform(sub_doc_key_str));
  };

  for (const auto &key : keys) {
    ASSERT_TRUE(may_match(EncodeSimpleSubDocKey(key))) << "Key: " << key;
    ASSERT_TRUE(may_match(EncodeSimpleSubDocKeyWithDifferentNonHashPart(key))) << "Key: " << key;
  }
  ASSERT_FALSE(may_match(EncodeSimpleSubDocKey(absent_key))) << "Key: " << absent_key;
}

// ------------------------------------------------------------------------------------------------
// DocKeyPrefixFilter.<k>
// ------------------------------------------------------------------------------------------------

namespace {

constexpr auto kFilterBits = rocksdb::FilterPolicy::kDefaultFixedSizeFilterBits;
constexpr DocKeyHash kHash = 0x1234;
constexpr ColocationId kColocationId = 16385;

dockv::KeyEntryValues Ints(std::initializer_list<int32_t> values) {
  dockv::KeyEntryValues result;
  for (auto v : values) {
    result.push_back(dockv::KeyEntryValue::Int32(v));
  }
  return result;
}

dockv::KeyEntryValues Prefix(const dockv::KeyEntryValues& values, size_t n) {
  return dockv::KeyEntryValues(values.begin(), values.begin() + std::min(n, values.size()));
}

struct KeyShape {
  dockv::KeyEntryValues hashed;
  dockv::KeyEntryValues range;
  ColocationId colocation_id = kColocationIdNotSet;

  dockv::DocKey DocKeyWith(size_t num_key_columns) const {
    const auto num_hashed = std::min(num_key_columns, hashed.size());
    const auto num_range = num_key_columns - num_hashed;
    auto hashed_part = Prefix(hashed, num_hashed);
    auto range_part = Prefix(range, num_range);
    if (colocation_id != kColocationIdNotSet) {
      if (hashed.empty()) {
        dockv::DocKey result(colocation_id);
        result.range_group() = std::move(range_part);
        return result;
      }
      return dockv::DocKey(colocation_id, kHash, std::move(hashed_part), std::move(range_part));
    }
    return hashed.empty()
        ? dockv::DocKey(std::move(range_part))
        : dockv::DocKey(kHash, std::move(hashed_part), std::move(range_part));
  }

  dockv::DocKey WholeDocKey() const { return DocKeyWith(hashed.size() + range.size()); }

  // A record key of the whole row: a column of the row at a hybrid time.
  std::string RecordKey() const {
    return dockv::SubDocKey(
        WholeDocKey(), dockv::KeyEntryValue::MakeColumnId(ColumnId(10)),
        HybridTime::FromMicros(1000)).Encode().ToStringBuffer();
  }

  // The bloom filter key can include the hash group's end marker, but never the range group's one.
  std::string ExpectedFilterKey(size_t k) const {
    auto encoded = DocKeyWith(k).Encode().ToStringBuffer();
    CHECK_EQ(encoded.back(), dockv::KeyEntryTypeAsChar::kGroupEnd);
    encoded.pop_back();
    return encoded;
  }
};

KeyShape RangeShape() { return KeyShape{.hashed = {}, .range = Ints({1, 2, 3})}; }
KeyShape HashShape() { return KeyShape{.hashed = Ints({1, 2}), .range = Ints({3, 4})}; }
KeyShape ColocatedRangeShape() {
  return KeyShape{.hashed = {}, .range = Ints({1, 2, 3}), .colocation_id = kColocationId};
}

std::string Transform(size_t k, Slice key) {
  DocDbAwarePrefixFilterPolicy policy(k, kFilterBits, nullptr);
  return policy.GetKeyTransformer()->Transform(key).ToBuffer();
}

std::vector<std::string> ExpectedNames() {
  std::vector<std::string> result;
  for (size_t k = 1; k <= 32; ++k) {
    result.push_back("DocKeyPrefixFilter." + std::to_string(k));
  }
  return result;
}

} // namespace

// A regular DB metadata key gives an empty bloom filter key.
TEST_F(DocDBFilterPolicyTest, PrefixFilterMetadataKey) {
  for (auto type : {dockv::KeyEntryType::kTransactionApplyState,
                    dockv::KeyEntryType::kVectorIndexMetadata}) {
    ASSERT_TRUE(dockv::IsRegularDBMetaKeyType(type));
    std::string key(1, static_cast<char>(type));
    key += std::string(16, '\x5a');
    for (size_t k : {1, 2, 32}) {
      ASSERT_EQ(Transform(k, key), "") << type << " k=" << k;
    }
  }
}

// A key that doesn't decode as a DocKey or a leading part of one gives an empty bloom filter key.
TEST_F(DocDBFilterPolicyTest, PrefixFilterNotADocKey) {
  for (const auto& key : {std::string("\x01\x02\x03", 3), std::string("\xfe\xfe")}) {
    ASSERT_FALSE(dockv::DocKey::TryGetEncodedSize(key, dockv::DocKeyPart::kWholeDocKey))
        << Slice(key).ToDebugHexString();
    for (size_t k : {1, 2}) {
      ASSERT_EQ(Transform(k, key), "") << Slice(key).ToDebugHexString();
    }
  }
}

// A special value after the k-th key column should not change the bloom filter key.
TEST_F(DocDBFilterPolicyTest, PrefixFilterSpecialValues) {
  for (auto special : {dockv::KeyEntryValue(dockv::KeyEntryType::kLowest),
                       dockv::KeyEntryValue(dockv::KeyEntryType::kHighest)}) {
    for (size_t pos = 0; pos != 3; ++pos) {
      auto range = Ints({1, 2, 3, 4});
      range[pos] = special;
      KeyShape range_shape{.hashed = {}, .range = range};
      const auto key = range_shape.WholeDocKey().Encode().ToStringBuffer();
      for (size_t k = pos + 1; k <= 4; ++k) {
        ASSERT_EQ(Transform(k, key), "") << special << " at " << pos << " k=" << k;
      }
      if (pos > 0) {
        ASSERT_EQ(Slice(Transform(pos, key)).ToDebugHexString(),
                  Slice(range_shape.ExpectedFilterKey(pos)).ToDebugHexString())
            << special << " at " << pos;
      }
      auto hashed = Ints({1, 2});
      auto hash_range = Ints({3, 4});
      if (pos < 2) {
        hashed[pos] = special;
      } else {
        hash_range[0] = special;
      }
      KeyShape hash_shape{.hashed = hashed, .range = hash_range};
      const auto hash_key = hash_shape.WholeDocKey().Encode().ToStringBuffer();
      for (size_t k = std::max<size_t>(pos + 1, 2); k <= 4; ++k) {
        ASSERT_EQ(Transform(k, hash_key), "") << special << " at " << pos << " k=" << k;
      }
    }
  }
}

// A key whose hash group has more than k hash columns gives an empty bloom filter key.
TEST_F(DocDBFilterPolicyTest, PrefixFilterHashGroupLongerThanK) {
  auto shape = HashShape();
  ASSERT_EQ(Transform(1, shape.RecordKey()), "");
  ASSERT_EQ(Transform(1, shape.WholeDocKey().Encode().AsSlice()), "");
}

// A key with fewer than k key columns gives an empty bloom filter key.
TEST_F(DocDBFilterPolicyTest, PrefixFilterFewerThanKColumns) {
  for (const auto& shape : {RangeShape(), HashShape(), ColocatedRangeShape()}) {
    const auto num_key_columns = shape.hashed.size() + shape.range.size();
    ASSERT_EQ(Transform(num_key_columns + 1, shape.RecordKey()), "");
    ASSERT_EQ(Transform(32, shape.RecordKey()), "");
    // A key prefix that ends after fewer than k key columns, such as a table's root key.
    for (size_t n = 0; n < num_key_columns; ++n) {
      ASSERT_EQ(Transform(n + 1, shape.DocKeyWith(n).Encode().AsSlice()), "")
          << "n=" << n << " " << shape.DocKeyWith(n);
    }
  }
}

TEST_F(DocDBFilterPolicyTest, PrefixFilterLeadingColumns) {
  for (const auto& shape : {RangeShape(), HashShape(), ColocatedRangeShape()}) {
    const auto num_key_columns = shape.hashed.size() + shape.range.size();
    for (size_t k = std::max<size_t>(shape.hashed.size(), 1); k <= num_key_columns; ++k) {
      const auto expected = shape.ExpectedFilterKey(k);
      // A record key of the whole row.
      ASSERT_EQ(Slice(Transform(k, shape.RecordKey())).ToDebugHexString(),
                Slice(expected).ToDebugHexString()) << "k=" << k << " " << shape.WholeDocKey();
      // The whole DocKey, as a point lookup gives it.
      ASSERT_EQ(Slice(Transform(k, shape.WholeDocKey().Encode().AsSlice())).ToDebugHexString(),
                Slice(expected).ToDebugHexString()) << "k=" << k;
      // Scans use a prefix with k key columns, and its bloom filter key should be the same.
      ASSERT_EQ(Slice(Transform(k, expected)).ToDebugHexString(),
                Slice(expected).ToDebugHexString()) << "k=" << k;
      // A DocKey of exactly k key columns, with its range group's end marker.
      ASSERT_EQ(Slice(Transform(k, shape.DocKeyWith(k).Encode().AsSlice())).ToDebugHexString(),
                Slice(expected).ToDebugHexString()) << "k=" << k;
    }
  }
  // If k is the number of hash columns, the bloom filter key includes the hash group's end marker.
  auto shape = HashShape();
  const auto expected = shape.ExpectedFilterKey(2);
  ASSERT_EQ(expected.back(), dockv::KeyEntryTypeAsChar::kGroupEnd);
  ASSERT_EQ(Transform(2, shape.RecordKey()), expected);
}

TEST_F(DocDBFilterPolicyTest, PrefixFilterKeysOfDifferentRows) {
  KeyShape a{.hashed = {}, .range = Ints({1, 2, 3})};
  KeyShape b{.hashed = {}, .range = Ints({1, 2, 4})};
  KeyShape c{.hashed = {}, .range = Ints({1, 5, 3})};
  ASSERT_EQ(Transform(2, a.RecordKey()), Transform(2, b.RecordKey()));
  ASSERT_NE(Transform(2, a.RecordKey()), Transform(2, c.RecordKey()));
  ASSERT_NE(Transform(3, a.RecordKey()), Transform(3, b.RecordKey()));
}

// New policies should not change the default one.
TEST_F(DocDBFilterPolicyTest, PrefixFilterNamesAndRegistration) {
  tablet::TabletOptions tablet_options;
  auto factory = CreateRocksDBTableFactory(
      tablet_options, StorageDbType::kRegular, /* info_log= */ nullptr,
      rocksdb::BlockBasedTableOptions());
  const auto& options =
      *static_cast<const rocksdb::BlockBasedTableOptions*>(factory->GetOptions());
  ASSERT_NE(options.filter_policy, nullptr);
  ASSERT_STREQ(options.filter_policy->Name(), "DocKeyV3Filter");
  ASSERT_NE(options.supported_filter_policies, nullptr);
  const auto& supported = *options.supported_filter_policies;

  const std::set<std::string> existing = {
      "DocKeyV3Filter", "DocKeyV2Filter", "DocKeyHashedComponentsFilter"};
  for (const auto& name : existing) {
    if (name != "DocKeyV3Filter") {
      ASSERT_TRUE(supported.contains(name)) << name;
    }
  }

  std::set<const rocksdb::FilterPolicy::KeyTransformer*> transformers;
  for (const auto& name : ExpectedNames()) {
    ASSERT_FALSE(existing.contains(name)) << name;
    auto it = supported.find(name);
    ASSERT_NE(it, supported.end()) << name;
    ASSERT_EQ(it->second->Name(), name);
    const auto* transformer = it->second->GetKeyTransformer();
    ASSERT_NE(transformer, nullptr) << name;
    ASSERT_TRUE(transformers.insert(transformer).second) << name << " shares its transformer";
  }
  ASSERT_EQ(supported.size(), 2 + ExpectedNames().size());

  // Intents DB SST files have no bloom filter.
  auto intents_factory = CreateRocksDBTableFactory(
      tablet_options, StorageDbType::kIntents, /* info_log= */ nullptr,
      rocksdb::BlockBasedTableOptions());
  const auto& intents_options =
      *static_cast<const rocksdb::BlockBasedTableOptions*>(intents_factory->GetOptions());
  ASSERT_EQ(intents_options.filter_policy, nullptr);
}

// Each regular DB would create 32 more policies if it didn't share them.
TEST_F(DocDBFilterPolicyTest, PrefixFilterMapSharedPerBlockSize) {
  tablet::TabletOptions tablet_options;
  auto options_of = [&tablet_options] {
    auto factory = CreateRocksDBTableFactory(
        tablet_options, StorageDbType::kRegular, /* info_log= */ nullptr,
        rocksdb::BlockBasedTableOptions());
    return *static_cast<const rocksdb::BlockBasedTableOptions*>(factory->GetOptions());
  };
  const auto first = options_of();
  const auto second = options_of();
  ASSERT_NE(first.supported_filter_policies, nullptr);
  ASSERT_EQ(first.supported_filter_policies.get(), second.supported_filter_policies.get());
  ASSERT_NE(first.filter_policy.get(), second.filter_policy.get());

  const auto saved_size = FLAGS_db_filter_block_size_bytes;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_filter_block_size_bytes) = saved_size * 2;
  const auto other_size = options_of();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_filter_block_size_bytes) = saved_size;
  ASSERT_NE(other_size.supported_filter_policies, nullptr);
  ASSERT_NE(other_size.supported_filter_policies.get(), first.supported_filter_policies.get());
  ASSERT_EQ(options_of().supported_filter_policies.get(), first.supported_filter_policies.get());
}

// DocKeyPrefixFilter.<k> should have the same format and error rate as DocKeyV3Filter.
TEST_F(DocDBFilterPolicyTest, PrefixFilterFormat) {
  DocDbAwareV3FilterPolicy v3(kFilterBits, nullptr);
  auto describe = [](const rocksdb::FilterPolicy& policy) {
    std::unique_ptr<FilterBitsBuilder> builder(policy.GetFilterBitsBuilder());
    size_t keys_per_block = 0;
    while (!builder->IsFull()) {
      builder->AddKey(Slice(std::to_string(keys_per_block)));
      ++keys_per_block;
    }
    std::unique_ptr<const char[]> buf;
    auto filter = builder->Finish(&buf);
    // The last 5 bytes are the number of probes and the number of cache lines.
    return Format("type=$0 size=$1 metadata=$2 keys_per_block=$3",
                  static_cast<int>(policy.GetFilterType()), filter.size(),
                  filter.Suffix(5).ToDebugHexString(), keys_per_block);
  };
  const auto expected = describe(v3);
  for (size_t k : {1, 3, 32}) {
    DocDbAwarePrefixFilterPolicy policy(k, kFilterBits, nullptr);
    ASSERT_EQ(describe(policy), expected) << "k=" << k;
  }
}

namespace {

struct ReadCounts {
  Status open_status;
  std::string filter_policy_name;
  size_t present_kept = 0;
  size_t absent_kept = 0;
  uint64_t checked = 0;
  uint64_t useful = 0;
};

// Writes an SST file of the given record keys with table_options.
std::string WriteSst(
    const rocksdb::BlockBasedTableOptions& table_options,
    const std::vector<std::string>& record_keys) {
  rocksdb::Options options;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_options));
  options.compression = rocksdb::kNoCompression;
  rocksdb::ImmutableCFOptions ioptions(options);
  auto ikc = std::make_shared<rocksdb::InternalKeyComparator>(rocksdb::BytewiseComparator());
  std::unique_ptr<rocksdb::WritableFileWriter> file_writer(
      rocksdb::test::GetWritableFileWriter(new rocksdb::test::StringSink()));
  rocksdb::IntTblPropCollectorFactories collectors;
  auto builder = ioptions.table_factory->NewTableBuilder(
      rocksdb::TableBuilderOptions(
          ioptions, ikc, collectors, rocksdb::kNoCompression, rocksdb::CompressionOptions(),
          /* skip_filters = */ false),
      rocksdb::TablePropertiesCollectorFactory::Context::kUnknownColumnFamily, file_writer.get());
  auto sorted = record_keys;
  std::sort(sorted.begin(), sorted.end());
  for (const auto& key : sorted) {
    builder->Add(rocksdb::InternalKey(key, 1, rocksdb::kTypeValue).Encode(), "value");
  }
  CHECK_OK(builder->Finish());
  CHECK_OK(file_writer->Flush());
  return static_cast<rocksdb::test::StringSink*>(file_writer->writable_file())->contents();
}

// Writes an SST file of the given record keys with writer_policy.
std::string WriteSst(
    std::shared_ptr<const rocksdb::FilterPolicy> writer_policy,
    const std::vector<std::string>& record_keys) {
  rocksdb::BlockBasedTableOptions table_options;
  table_options.filter_policy = std::move(writer_policy);
  return WriteSst(table_options, record_keys);
}

ReadCounts OpenAndCheck(
    const std::string& contents, const std::vector<std::string>& present_filter_keys,
    const std::vector<std::string>& absent_filter_keys,
    const rocksdb::BloomFilterAwareFileFilter& file_filter =
        rocksdb::BloomFilterAwareFileFilter(
            /* policy_groups= */ std::numeric_limits<uint64_t>::max())) {
  ReadCounts r;
  tablet::TabletOptions tablet_options;
  // A tablet always has a block cache; without one the reader loads no fixed-size bloom filter.
  tablet_options.block_cache = rocksdb::NewLRUCache(8_MB);
  rocksdb::Options options;
  options.table_factory = CreateRocksDBTableFactory(
      tablet_options, StorageDbType::kRegular, /* info_log= */ nullptr,
      rocksdb::BlockBasedTableOptions());
  options.statistics = rocksdb::CreateDBStatisticsForTests();
  options.compression = rocksdb::kNoCompression;
  rocksdb::ImmutableCFOptions ioptions(options);
  rocksdb::EnvOptions soptions;
  auto ikc = std::make_shared<rocksdb::InternalKeyComparator>(rocksdb::BytewiseComparator());
  auto file_reader = std::make_unique<rocksdb::RandomAccessFileReader>(
      std::unique_ptr<rocksdb::RandomAccessFile>(
          new rocksdb::test::StringSource(contents, 1, false)),
      rocksdb::Env::Default());
  std::unique_ptr<rocksdb::TableReader> reader;
  r.open_status = ioptions.table_factory->NewTableReader(
      rocksdb::TableReaderOptions(ioptions, soptions, ikc), std::move(file_reader),
      contents.size(), &reader);
  if (!r.open_status.ok()) {
    return r;
  }
  r.filter_policy_name = reader->GetTableProperties()->filter_policy_name;
  for (bool present : {true, false}) {
    for (const auto& key : present ? present_filter_keys : absent_filter_keys) {
      rocksdb::FilterKeyCache filter_key_cache(key);
      if (file_filter.Filter(
              rocksdb::QueryOptions{}, key, &filter_key_cache, nullptr, reader.get())) {
        ++(present ? r.present_kept : r.absent_kept);
      }
    }
  }
  r.checked = options.statistics->getTickerCount(rocksdb::BLOOM_FILTER_CHECKED);
  r.useful = options.statistics->getTickerCount(rocksdb::BLOOM_FILTER_USEFUL);
  return r;
}

} // namespace

// A debug build fails to open an SST file if its bloom filter is not registered.
TEST_F(DocDBFilterPolicyTest, PrefixFilterFileOpensAndIsChecked) {
  constexpr int kRows = 500;
  std::vector<std::string> records, present, absent;
  for (int i = 0; i < kRows; ++i) {
    KeyShape row{.hashed = {}, .range = Ints({1, i, 7, i % 5})};
    records.push_back(row.RecordKey());
    present.push_back(row.ExpectedFilterKey(3));
    KeyShape missing{.hashed = {}, .range = Ints({1, i, 8, 0})};
    absent.push_back(missing.ExpectedFilterKey(3));
  }
  auto contents = WriteSst(
      std::make_shared<const DocDbAwarePrefixFilterPolicy>(3, kFilterBits, nullptr), records);
  auto r = OpenAndCheck(contents, present, absent);
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.filter_policy_name, "DocKeyPrefixFilter.3");
  ASSERT_EQ(r.present_kept, kRows);
  ASSERT_LT(r.absent_kept, kRows / 10);
  ASSERT_GT(r.checked, 0);
  ASSERT_GT(r.useful, 0);
}

// Such keys are not added to the bloom filter, so they should never exclude the SST file.
TEST_F(DocDBFilterPolicyTest, PrefixFilterSkipsEmptyFilterKeys) {
  KeyShape row{.hashed = {}, .range = Ints({1, 2, 3})};
  KeyShape short_row{.hashed = {}, .range = Ints({4, 5})};
  KeyShape under_short_row{.hashed = {}, .range = Ints({4, 5, 6})};
  std::string metadata_key(1, dockv::KeyEntryTypeAsChar::kTransactionApplyState);
  metadata_key += std::string(16, '\x5a');
  const std::vector<std::string> records = {
      row.RecordKey(), short_row.RecordKey(), metadata_key};

  const auto contents = WriteSst(
      std::make_shared<const DocDbAwarePrefixFilterPolicy>(3, kFilterBits, nullptr), records);
  auto r = OpenAndCheck(contents, records, {under_short_row.RecordKey()});
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.filter_policy_name, "DocKeyPrefixFilter.3");
  ASSERT_EQ(r.present_kept, records.size());
  ASSERT_EQ(r.absent_kept, 0);
  ASSERT_EQ(r.checked, 2);
}

namespace {

Schema MakeSchema(size_t num_hash, size_t num_range, std::optional<uint32_t> value) {
  std::vector<ColumnSchema> columns;
  for (size_t i = 0; i != num_hash; ++i) {
    columns.emplace_back(Format("h$0", i), DataType::INT32, ColumnKind::HASH);
  }
  for (size_t i = 0; i != num_range; ++i) {
    columns.emplace_back(Format("r$0", i), DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST);
  }
  columns.emplace_back("v", DataType::INT32);
  TableProperties properties;
  if (value) {
    properties.SetBloomFilterPrefixColumns(*value);
  }
  return Schema(columns, properties);
}

} // namespace

TEST_F(DocDBFilterPolicyTest, PrefixFilterColumns) {
  constexpr auto kYsql = TableType::PGSQL_TABLE_TYPE;
  auto columns = [](size_t num_hash, size_t num_range, std::optional<uint32_t> value) {
    return PrefixFilterColumns(
        kYsql, Colocated::kFalse, MakeSchema(num_hash, num_range, value));
  };
  // A range-sharded table with 4 key columns.
  ASSERT_EQ(columns(0, 4, 3), 3);
  ASSERT_EQ(columns(0, 4, 0), std::nullopt);
  ASSERT_EQ(columns(0, 4, 1), 1);
  ASSERT_EQ(columns(0, 4, 4), 4);
  ASSERT_EQ(columns(0, 4, 5), std::nullopt);
  ASSERT_EQ(columns(0, 4, std::nullopt), std::nullopt);
  // A hash-sharded table with 2 hash and 2 range columns: at least the hash columns.
  ASSERT_EQ(columns(2, 2, 1), std::nullopt);
  ASSERT_EQ(columns(2, 2, 2), 2);
  ASSERT_EQ(columns(2, 2, 4), 4);
  ASSERT_EQ(columns(2, 2, 0), std::nullopt);
  // At most 32, whatever the number of key columns.
  ASSERT_EQ(columns(0, 40, 32), 32);
  ASSERT_EQ(columns(0, 40, 33), std::nullopt);
  // Not a YSQL table, colocated, or a cotable id: the default bloom filter, whatever the value.
  const auto schema = MakeSchema(0, 4, 3);
  auto with_cotable_id = schema;
  with_cotable_id.set_cotable_id(Uuid::Generate());
  ASSERT_EQ(PrefixFilterColumns(kYsql, Colocated::kFalse, schema), 3);
  ASSERT_EQ(PrefixFilterColumns(TableType::YQL_TABLE_TYPE, Colocated::kFalse, schema),
            std::nullopt);
  ASSERT_EQ(PrefixFilterColumns(kYsql, Colocated::kTrue, schema), std::nullopt);
  ASSERT_EQ(PrefixFilterColumns(kYsql, Colocated::kFalse, with_cotable_id), std::nullopt);
}

// Only DocKeyPrefixFilter.<k> policies should be in the kPrefixColumns group.
TEST_F(DocDBFilterPolicyTest, PrefixFilterPolicyRecognized) {
  tablet::TabletOptions tablet_options;
  auto factory = CreateRocksDBTableFactory(
      tablet_options, StorageDbType::kRegular, /* info_log= */ nullptr,
      rocksdb::BlockBasedTableOptions());
  const auto& options =
      *static_cast<const rocksdb::BlockBasedTableOptions*>(factory->GetOptions());
  const auto up_to_v3 = BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr();
  const auto prefix_columns =
      BloomFilterPolicyGroups(BloomFilterPolicyGroup::kPrefixColumns).ToUIntPtr();
  ASSERT_EQ(options.filter_policy->GroupMask(), up_to_v3);
  size_t num_prefix = 0;
  for (const auto& [name, policy] : *options.supported_filter_policies) {
    const bool is_prefix = name.starts_with("DocKeyPrefixFilter.");
    ASSERT_EQ(policy->GroupMask(), is_prefix ? prefix_columns : up_to_v3) << name;
    num_prefix += is_prefix;
  }
  ASSERT_EQ(num_prefix, 32);
}

TEST_F(DocDBFilterPolicyTest, UpToV3KeepsPrefixFilterFiles) {
  constexpr int kRows = 500;
  std::vector<std::string> records, present, absent, present_v3, absent_v3;
  for (int i = 0; i < kRows; ++i) {
    KeyShape row{.hashed = {}, .range = Ints({i, 1, 7})};
    records.push_back(row.RecordKey());
    present.push_back(row.ExpectedFilterKey(3));
    present_v3.push_back(row.ExpectedFilterKey(1));
    KeyShape missing{.hashed = {}, .range = Ints({i, 1, 8})};
    absent.push_back(missing.ExpectedFilterKey(3));
    KeyShape missing_v3{.hashed = {}, .range = Ints({kRows + i, 1, 7})};
    absent_v3.push_back(missing_v3.ExpectedFilterKey(1));
  }
  const rocksdb::BloomFilterAwareFileFilter up_to_v3_only(
      BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr());
  auto prefix_file = WriteSst(
      std::make_shared<const DocDbAwarePrefixFilterPolicy>(3, kFilterBits, nullptr), records);
  auto r = OpenAndCheck(prefix_file, present, absent, up_to_v3_only);
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.present_kept, kRows);
  ASSERT_EQ(r.absent_kept, kRows);
  ASSERT_EQ(r.checked, 0);

  auto v3_file = WriteSst(
      std::make_shared<const DocDbAwareV3FilterPolicy>(kFilterBits, nullptr), records);
  r = OpenAndCheck(v3_file, present_v3, absent_v3, up_to_v3_only);
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.present_kept, kRows);
  ASSERT_LT(r.absent_kept, kRows / 10);
  ASSERT_GT(r.checked, 0);
}

}  // namespace yb::docdb
