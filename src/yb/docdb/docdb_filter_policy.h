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

#include <memory>
#include <optional>
#include <string>

#include "yb/common/common_fwd.h"
#include "yb/common/common_types.pb.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/rocksdb/filter_policy.h"
#include "yb/rocksdb/rocksdb_fwd.h"

namespace yb::docdb {

// If there are no hash columns, DocKeyV3Filter covers the first range column.
inline size_t MaxKeyColumnsForUpToV3Filters(size_t num_hash_key_columns) {
  return num_hash_key_columns ? num_hash_key_columns : 1;
}

class DocDbAwareFilterPolicyBase : public rocksdb::FilterPolicy {
 public:
  explicit DocDbAwareFilterPolicyBase(size_t filter_block_size_bits, rocksdb::Logger* logger) {
    builtin_policy_.reset(rocksdb::NewFixedSizeFilterPolicy(
        filter_block_size_bits, rocksdb::FilterPolicy::kDefaultFixedSizeFilterErrorRate, logger));
  }

  void CreateFilter(const Slice* keys, int n, std::string* dst) const override;

  bool KeyMayMatch(const Slice& key, const Slice& filter) const override;

  rocksdb::FilterBitsBuilder* GetFilterBitsBuilder() const override;

  rocksdb::FilterBitsReader* GetFilterBitsReader(const Slice& contents) const override;

  FilterType GetFilterType() const override;

  // The number of leading key columns that the bloom filter covers.
  virtual size_t NumKeyColumns(size_t num_hash_key_columns) const = 0;

 private:
  std::unique_ptr<const rocksdb::FilterPolicy> builtin_policy_;
};

// This filter policy only takes into account hashed components of keys for filtering.
class DocDbAwareHashedComponentsFilterPolicy : public DocDbAwareFilterPolicyBase {
 public:
  DocDbAwareHashedComponentsFilterPolicy(size_t filter_block_size_bits, rocksdb::Logger* logger)
      : DocDbAwareFilterPolicyBase(filter_block_size_bits, logger) {}

  const char* Name() const override { return "DocKeyHashedComponentsFilter"; }

  const KeyTransformer* GetKeyTransformer() const override;

  rocksdb::FilterGroupsMask GroupMask() const override {
    return BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr();
  }

  size_t NumKeyColumns(size_t num_hash_key_columns) const override { return num_hash_key_columns; }
};

// Together with the fix for BlockBasedTableBuild::Add
// (https://github.com/yugabyte/yugabyte-db/issues/6435) we also disable DocKeyV2Filter
// for range-partitioned tablets. For hash-partitioned tablets it will be supported during read
// path and will work the same way as DocDbAwareV3FilterPolicy.
class DocDbAwareV2FilterPolicy : public DocDbAwareFilterPolicyBase {
 public:
  DocDbAwareV2FilterPolicy(size_t filter_block_size_bits, rocksdb::Logger* logger)
      : DocDbAwareFilterPolicyBase(filter_block_size_bits, logger) {}

  const char* Name() const override { return "DocKeyV2Filter"; }

  const KeyTransformer* GetKeyTransformer() const override;

  rocksdb::FilterGroupsMask GroupMask() const override {
    return BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr();
  }

  size_t NumKeyColumns(size_t num_hash_key_columns) const override { return num_hash_key_columns; }
};

// This filter policy takes into account following parts of keys for filtering:
// - For range-based partitioned tables (such tables have 0 hashed components):
// use all hash components of the doc key.
// - For hash-based partitioned tables (such tables have >0 hashed components):
// use first range component of the doc key.
class DocDbAwareV3FilterPolicy : public DocDbAwareFilterPolicyBase {
 public:
  DocDbAwareV3FilterPolicy(size_t filter_block_size_bits, rocksdb::Logger* logger)
      : DocDbAwareFilterPolicyBase(filter_block_size_bits, logger) {}

  const char* Name() const override { return "DocKeyV3Filter"; }

  const KeyTransformer* GetKeyTransformer() const override;

  rocksdb::FilterGroupsMask GroupMask() const override {
    return BloomFilterPolicyGroups(BloomFilterPolicyGroup::kUpToV3).ToUIntPtr();
  }

  size_t NumKeyColumns(size_t num_hash_key_columns) const override {
    return MaxKeyColumnsForUpToV3Filters(num_hash_key_columns);
  }
};

// Same as PostgreSQL's INDEX_MAX_KEYS.
inline constexpr size_t kMaxDocKeyPrefixFilterColumns = 32;

// The name of DocDbAwarePrefixFilterPolicy, stored in each SST file that uses it.
std::string DocKeyPrefixFilterName(size_t num_key_columns);

// Covers the first num_key_columns key columns. If a key doesn't have all of them, its bloom filter
// key is empty, so it is not added to the bloom filter and never excludes an SST file.
class DocDbAwarePrefixFilterPolicy : public DocDbAwareFilterPolicyBase {
 public:
  DocDbAwarePrefixFilterPolicy(
      size_t num_key_columns, size_t filter_block_size_bits, rocksdb::Logger* logger);

  const char* Name() const override { return name_.c_str(); }

  const KeyTransformer* GetKeyTransformer() const override;

  // Also has a bit for the number of key columns, see MaxKeyColumnsForFilters().
  rocksdb::FilterGroupsMask GroupMask() const override {
    return BloomFilterPolicyGroups(BloomFilterPolicyGroup::kPrefixColumns).ToUIntPtr() |
           (rocksdb::FilterGroupsMask{1} << (kKeyColumnsShift + num_key_columns_));
  }

  static constexpr size_t kKeyColumnsShift = 8;

  size_t NumKeyColumns(size_t num_hash_key_columns) const override { return num_key_columns_; }

 private:
  const size_t num_key_columns_;
  const std::string name_;
};

// Returns the most key columns, up to max_key_columns, that one of the bloom filters covers, or 0.
size_t MaxKeyColumnsForFilters(
    rocksdb::FilterGroupsMask filter_groups_mask, size_t max_key_columns,
    size_t up_to_v3_key_columns);

// Returns the number of leading key columns that DocKeyPrefixFilter.<k> of new SST files should
// cover. Returns nullopt if the table should use the default bloom filter, also when its value is
// out of range. Doesn't check the preview flag.
// colocated - the tablet's colocated flag, or whether the schema has a colocation id for a read.
std::optional<size_t> GetNumColumnsForPrefixBloomFilter(
    TableType table_type, Colocated colocated, const Schema& schema);

}  // namespace yb::docdb
