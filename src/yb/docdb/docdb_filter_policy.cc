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

#include "yb/docdb/docdb_filter_policy.h"

#include <array>

#include "yb/dockv/doc_key.h"
#include "yb/dockv/value_type.h"

#include "yb/common/schema.h"

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"

namespace yb::docdb {

namespace {

template<dockv::DocKeyPart doc_key_part>
class DocKeyComponentsExtractor : public rocksdb::FilterPolicy::KeyTransformer {
 public:
  DocKeyComponentsExtractor(const DocKeyComponentsExtractor&) = delete;
  DocKeyComponentsExtractor& operator=(const DocKeyComponentsExtractor&) = delete;

  static DocKeyComponentsExtractor& GetInstance() {
    static DocKeyComponentsExtractor<doc_key_part> instance;
    return instance;
  }

  // For encoded DocKey extracts specified part, for non-DocKey (regular DB meta keys, intents DB
  // reverse index) returns empty key, so they will always match the filter.
  Slice Transform(Slice key) const override {
    auto size = dockv::DocKey::TryGetEncodedSize(key, doc_key_part);
    return size ? Slice(key.data(), *size) : Slice();
  }

 private:
  DocKeyComponentsExtractor() = default;
};

class HashedDocKeyUpToHashComponentsExtractor : public rocksdb::FilterPolicy::KeyTransformer {
 public:
  HashedDocKeyUpToHashComponentsExtractor(const HashedDocKeyUpToHashComponentsExtractor&) = delete;
  HashedDocKeyUpToHashComponentsExtractor& operator=(
      const HashedDocKeyUpToHashComponentsExtractor&) = delete;

  static HashedDocKeyUpToHashComponentsExtractor& GetInstance() {
    static HashedDocKeyUpToHashComponentsExtractor instance;
    return instance;
  }

  // For encoded DocKey with hash code present extracts prefix up to hashed components,
  // for non-DocKey or DocKey without hash code (for range-partitioned tables) returns empty key,
  // so they will always match the filter.
  Slice Transform(Slice key) const override {
    auto size_and_hash_present =
        dockv::DocKey::TryGetEncodedSizeAndHashPresent(key, dockv::DocKeyPart::kUpToHash);
    return (size_and_hash_present && size_and_hash_present->second)
        ? Slice(key.data(), size_and_hash_present->first) : Slice();
  }

 private:
  HashedDocKeyUpToHashComponentsExtractor() = default;
};

// One instance per num_key_columns, because FilterKeyCache compares key transformers by pointer.
class DocKeyPrefixExtractor : public rocksdb::FilterPolicy::KeyTransformer {
 public:
  // Not explicit, so the instances array below can be initialized from the numbers.
  DocKeyPrefixExtractor(size_t num_key_columns) // NOLINT
      : num_key_columns_(num_key_columns) {}
  DocKeyPrefixExtractor(const DocKeyPrefixExtractor&) = delete;
  DocKeyPrefixExtractor& operator=(const DocKeyPrefixExtractor&) = delete;

  static const DocKeyPrefixExtractor& GetInstance(size_t num_key_columns) {
    CHECK_GE(num_key_columns, 1);
    CHECK_LE(num_key_columns, kMaxDocKeyPrefixFilterColumns);
    return Instances()[num_key_columns - 1];
  }

  Slice Transform(Slice key) const override {
    // A regular DB metadata key gives an empty bloom filter key.
    if (key.empty() ||
        dockv::IsRegularDBMetaKeyType(static_cast<dockv::KeyEntryType>(key[0]))) {
      return Slice();
    }
    auto size = dockv::DocKey::TryGetEncodedPrefixSize(key, num_key_columns_);
    return size ? Slice(key.data(), *size) : Slice();
  }

 private:
  static const DocKeyPrefixExtractor* Instances() {
    static const DocKeyPrefixExtractor instances[] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
    static_assert(std::size(instances) == kMaxDocKeyPrefixFilterColumns);
    return instances;
  }

  const size_t num_key_columns_;
};

} // namespace

void DocDbAwareFilterPolicyBase::CreateFilter(
    const rocksdb::Slice* keys, int n, std::string* dst) const {
  CHECK_GT(n, 0);
  return builtin_policy_->CreateFilter(keys, n, dst);
}

bool DocDbAwareFilterPolicyBase::KeyMayMatch(
    const rocksdb::Slice& key, const rocksdb::Slice& filter) const {
  return builtin_policy_->KeyMayMatch(key, filter);
}

rocksdb::FilterBitsBuilder* DocDbAwareFilterPolicyBase::GetFilterBitsBuilder() const {
  return builtin_policy_->GetFilterBitsBuilder();
}

rocksdb::FilterBitsReader* DocDbAwareFilterPolicyBase::GetFilterBitsReader(
    const rocksdb::Slice& contents) const {
  return builtin_policy_->GetFilterBitsReader(contents);
}

rocksdb::FilterPolicy::FilterType DocDbAwareFilterPolicyBase::GetFilterType() const {
  return builtin_policy_->GetFilterType();
}

const rocksdb::FilterPolicy::KeyTransformer*
DocDbAwareHashedComponentsFilterPolicy::GetKeyTransformer() const {
  return &DocKeyComponentsExtractor<dockv::DocKeyPart::kUpToHash>::GetInstance();
}

const rocksdb::FilterPolicy::KeyTransformer*
DocDbAwareV2FilterPolicy::GetKeyTransformer() const {
  // We want for DocDbAwareV2FilterPolicy to disable bloom filtering during read path for
  // range-partitioned tablets (see https://github.com/yugabyte/yugabyte-db/issues/6435,
  // https://github.com/yugabyte/yugabyte-db/issues/8731).
  return &HashedDocKeyUpToHashComponentsExtractor::GetInstance();
}

const rocksdb::FilterPolicy::KeyTransformer*
DocDbAwareV3FilterPolicy::GetKeyTransformer() const {
  return &DocKeyComponentsExtractor<dockv::DocKeyPart::kUpToHashOrFirstRange>::GetInstance();
}

std::string DocKeyPrefixFilterName(size_t num_key_columns) {
  return Format("DocKeyPrefixFilter.$0", num_key_columns);
}

DocDbAwarePrefixFilterPolicy::DocDbAwarePrefixFilterPolicy(
    size_t num_key_columns, size_t filter_block_size_bits, rocksdb::Logger* logger)
    : DocDbAwareFilterPolicyBase(filter_block_size_bits, logger),
      num_key_columns_(num_key_columns),
      name_(DocKeyPrefixFilterName(num_key_columns)) {
  CHECK_GE(num_key_columns, 1);
  CHECK_LE(num_key_columns, kMaxDocKeyPrefixFilterColumns);
}

const rocksdb::FilterPolicy::KeyTransformer*
DocDbAwarePrefixFilterPolicy::GetKeyTransformer() const {
  return &DocKeyPrefixExtractor::GetInstance(num_key_columns_);
}

size_t MaxKeyColumnsForFilters(
    rocksdb::FilterGroupsMask filter_groups_mask, size_t max_key_columns,
    size_t up_to_v3_key_columns) {
  size_t result = 0;
  if ((filter_groups_mask & BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr()) &&
      up_to_v3_key_columns <= max_key_columns) {
    result = up_to_v3_key_columns;
  }
  for (size_t k = std::min(max_key_columns, kMaxDocKeyPrefixFilterColumns); k > result; --k) {
    if (filter_groups_mask & (rocksdb::FilterGroupsMask{1} <<
                              (DocDbAwarePrefixFilterPolicy::kKeyColumnsShift + k))) {
      return k;
    }
  }
  return result;
}

std::optional<size_t> GetNumColumnsForPrefixBloomFilter(
    TableType table_type, Colocated colocated, const Schema& schema) {
  if (table_type != TableType::PGSQL_TABLE_TYPE || colocated || schema.has_cotable_id()) {
    return std::nullopt;
  }
  const auto& value = schema.table_properties().bloom_filter_prefix_columns();
  if (!value || *value == 0 || *value < schema.num_hash_key_columns() ||
      *value > std::min(kMaxDocKeyPrefixFilterColumns, schema.num_key_columns())) {
    return std::nullopt;
  }
  return *value;
}

}   // namespace yb::docdb
