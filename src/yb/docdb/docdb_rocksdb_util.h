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
#include <optional>

#include "yb/docdb/bounded_rocksdb_iterator.h"
#include "yb/docdb/docdb_filter_policy.h"
#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/docdb_types.h"

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/db.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/rate_limiter.h"
#include "yb/rocksdb/table.h"

#include "yb/tablet/tablet_options.h"

#include "yb/util/slice.h"

namespace yb::docdb {

// Map from old cotable id to new cotable id.
// Used to restore snapshot to a new database/tablegroup and update cotable ids in the frontiers.
using CotableIdsMap = std::unordered_map<Uuid, Uuid>;

const int kDefaultGroupNo = 0;

dockv::KeyBytes AppendDocHt(Slice key, const DocHybridTime& doc_ht);

YB_DEFINE_ENUM(BloomFilterMode, (kInactive)(kFixed)(kVariable));

// Returns the groups whose bloom filters are enabled for a new iterator over the table:
// - only kHashOrFirstRange if the table doesn't use DocKeyPrefixFilter.<k> (see
//   GetNumColumnsForPrefixBloomFilter()), or if use_docdb_aware_bloom_filter or
//   ysql_yb_enable_prefix_columns_bloom_filter is off.
// - both groups otherwise.
// The preview flag can change at runtime, so call it once per iterator and use the same result for
// the iterator's user keys for bloom filter.
BloomFilterPolicyGroups GetEnabledBloomFilterPolicyGroups(
    TableType table_type, Colocated colocated, const Schema& schema);

// User key for checking bloom filters, safe for all of them. See
// ReadOptions::common_user_key_for_filter for which keys a read can use.
class UserKeyForFilter {
 public:
  // An empty key, which doesn't exclude any SST files.
  UserKeyForFilter() = default;

  // For reading a single DocKey: user_key is its full encoding, without the hybrid time, and can
  // have subkeys after it. If all records the iterator needs have this DocKey, the key is safe for
  // all bloom filters, because they also have the same bloom filter key as user_key.
  // Conflict checks also use it for the root key of a table, see TODO in conflict_resolution.cc.
  static UserKeyForFilter WholeKey(Slice user_key);

  // For a scan: the prefix of user_key with its first num_key_columns key columns. If all records
  // the iterator needs have the same values in these columns, the key is safe for all bloom
  // filters. Fails if num_key_columns is 0, if user_key doesn't have all of these columns, or if
  // the prefix would only include a part of the hash columns.
  static Result<UserKeyForFilter> Prefix(Slice user_key, size_t num_key_columns);

  Slice AsSlice() const { return user_key_; }

 private:
  explicit UserKeyForFilter(Slice user_key) : user_key_(user_key) {}

  Slice user_key_;
};

// User key that is only safe for bloom filters of BloomFilterPolicyGroup::kHashOrFirstRange: the
// columns after the ones they use can differ between the records the iterator needs, and
// DocKeyPrefixFilter.<k> can use those too. It is a separate type, so it can't reach an iterator
// that checks other bloom filters, except through UpdateFilterKey(), which checks it at runtime.
class UserKeyForHashOrFirstRangeFilter {
 public:
  explicit UserKeyForHashOrFirstRangeFilter(Slice user_key) : user_key_(user_key) {}

  Slice AsSlice() const { return user_key_; }

 private:
  Slice user_key_;
};

// Whether an iterator with read_options checks bloom filters other than
// BloomFilterPolicyGroup::kHashOrFirstRange, so UserKeyForHashOrFirstRangeFilter is not safe.
bool ChecksFiltersOtherThanHashOrFirstRange(const rocksdb::ReadOptions& read_options);

class BloomFilterOptions {
 public:
  // The iterator doesn't check any bloom filters, so policy_groups() is not used.
  static BloomFilterOptions Inactive() {
    return BloomFilterOptions(
        BloomFilterMode::kInactive, Slice(), BloomFilterPolicyGroup::kHashOrFirstRange);
  }

  // common_user_key_for_filter should be the same for all rows the read can return, because SST
  // files it excludes are never read. An empty key doesn't exclude any SST files.
  static BloomFilterOptions Variable(
      BloomFilterPolicyGroups policy_groups, UserKeyForFilter common_user_key_for_filter) {
    return BloomFilterOptions(
        BloomFilterMode::kVariable, common_user_key_for_filter.AsSlice(), policy_groups);
  }

  static BloomFilterOptions Fixed(
      UserKeyForFilter key, BloomFilterPolicyGroups policy_groups) {
    return BloomFilterOptions(BloomFilterMode::kFixed, key.AsSlice(), policy_groups);
  }

  static BloomFilterOptions Fixed(UserKeyForHashOrFirstRangeFilter key) {
    return BloomFilterOptions(
        BloomFilterMode::kFixed, key.AsSlice(), BloomFilterPolicyGroup::kHashOrFirstRange);
  }

  // Switches from variable to fixed mode with the same key. Should only be called if no other bloom
  // filter key can exclude more SST files, see HybridScanChoices::PrepareIterator().
  void SwitchToFixed() {
    DCHECK_EQ(mode_, BloomFilterMode::kVariable);
    mode_ = BloomFilterMode::kFixed;
  }

  // Makes the iterator collect filter_policies(). Only has effect in variable mode.
  void CollectFilterPolicies() {
    collect_filter_policies_ = true;
  }

  // allow_variable should only be set if the caller calls UpdateFilterKey() before reading rows
  // with another bloom filter key, for example for each row of a batched fetch by ybctid or for
  // scan targets of an IN list.
  static Result<BloomFilterOptions> Make(
      const DocReadContext& doc_read_context, Slice lower, Slice upper,
      AllowVariableBloomFilter allow_variable, BloomFilterPolicyGroups policy_groups);

  // Same as Make(), but the caller has already counted the leading key columns that both bounds
  // share (see DocKey::NumSharedLeadingKeyColumns()). policy_groups should have kPrefixColumns.
  static Result<BloomFilterOptions> MakeForSharedColumns(
      const Schema& schema, Slice lower, size_t num_shared_key_columns,
      AllowVariableBloomFilter allow_variable, BloomFilterPolicyGroups policy_groups);

  BloomFilterPolicyGroups policy_groups() const {
    return policy_groups_;
  }

  BloomFilterMode mode() const {
    return mode_;
  }

  bool collect_filter_policies() const {
    return collect_filter_policies_;
  }

  // The fixed-mode key, or the variable mode's up-front key.
  Slice common_user_key_for_filter() const {
    return common_user_key_for_filter_;
  }

 private:
  // Private, so the functions above make sure that common_user_key_for_filter is safe for
  // policy_groups.
  BloomFilterOptions(
      BloomFilterMode mode, Slice common_user_key_for_filter, BloomFilterPolicyGroups policy_groups)
      : mode_(mode), common_user_key_for_filter_(common_user_key_for_filter),
        policy_groups_(policy_groups) {
  }

  BloomFilterMode mode_;
  Slice common_user_key_for_filter_;
  BloomFilterPolicyGroups policy_groups_;
  bool collect_filter_policies_ = false;
};

// The iterator completely ignores SST files that bloom_filter excludes, see UserKeyForFilter for
// which keys are safe.
// Note: bloom_filter should be specified explicitly to avoid using it incorrectly by default.
// Set `cache_restart_block_keys` to kTrue to allow underlying block iterator to cache block
// entries per restart block. This could be useful for a backward scan, but should not be used for
// a forward scan.
BoundedRocksDbIterator CreateRocksDBIterator(
    rocksdb::DB* rocksdb,
    const KeyBounds* docdb_key_bounds,
    const BloomFilterOptions& bloom_filter,
    const rocksdb::QueryId query_id,
    std::shared_ptr<rocksdb::ReadFileFilter> file_filter,
    const Slice* iterate_upper_bound,
    rocksdb::CacheRestartBlockKeys cache_restart_block_keys,
    rocksdb::Statistics* statistics = nullptr);

// Values and transactions committed later than high_ht can be skipped, so we won't spend time
// for re-requesting pending transaction status if we already know it wasn't committed at high_ht.
// Set `kFastBackwardScan` flag only if an iterator will be used for a backward scan. In this
// case the iterator would use an optimized version of backward scan. Tested for YSQL only.
IntentAwareIteratorPtr CreateIntentAwareIterator(
    const DocDB& doc_db,
    const BloomFilterOptions& bloom_filter,
    const rocksdb::QueryId query_id,
    const TransactionOperationContext& transaction_context,
    const ReadOperationData& read_operation_data,
    std::shared_ptr<rocksdb::ReadFileFilter> file_filter = nullptr,
    const Slice* iterate_upper_bound = nullptr,
    IntentAwareIteratorFlags flags = {});

// Set `cache_restart_block_keys` to kTrue to allow underlying block iterator to cache block
// entries per restart block. This could be useful for a backward scan, but should not be used for
// a forward scan.
BoundedRocksDbIterator CreateIntentsIteratorWithHybridTimeFilter(
    rocksdb::DB* intentsdb,
    const TransactionStatusManager* status_manager,
    const KeyBounds* docdb_key_bounds,
    const Slice* iterate_upper_bound,
    rocksdb::CacheRestartBlockKeys cache_restart_block_keys,
    rocksdb::Statistics* statistics = nullptr,
    bool use_ht_file_filter = true);

std::shared_ptr<rocksdb::RocksDBPriorityThreadPoolMetrics> CreateRocksDBPriorityThreadPoolMetrics(
    scoped_refptr<yb::MetricEntity> entity);

// Request RocksDB compaction and wait until it completes.
Status ForceRocksDBCompact(rocksdb::DB* db, const rocksdb::CompactRangeOptions& options);

rocksdb::Options TEST_AutoInitFromRocksDBFlags();

rocksdb::BlockBasedTableOptions TEST_AutoInitFromRocksDbTableFlags();

Result<rocksdb::CompressionType> TEST_GetConfiguredCompressionType(const std::string& flag_value);

Result<rocksdb::KeyValueEncodingFormat> GetConfiguredKeyValueEncodingFormat(
    const std::string& flag_value);

// Defines how rate limiter is shared across a node
YB_DEFINE_ENUM(RateLimiterSharingMode, (NONE)(TSERVER));

// Extracts rate limiter's sharing mode depending on the value of
// flag `FLAGS_rocksdb_compact_flush_rate_limit_sharing_mode`;
// `RateLimiterSharingMode::NONE` is returned if extraction failed
RateLimiterSharingMode GetRocksDBRateLimiterSharingMode();

// Creates `rocksdb::RateLimiter` taking into account related GFlags,
// calls `rocksdb::NewGenericRateLimiter` internally
std::shared_ptr<rocksdb::RateLimiter> CreateRocksDBRateLimiter();

// Initialize the RocksDB base 'options' that are common for regular DB and intents DB.
// The 'statistics' object provided by the caller will be used by RocksDB to maintain the stats for
// the tablet.
void InitRocksDBBaseOptions(
    rocksdb::Options* options, const std::string& log_prefix, const TabletId& tablet_id,
    const tablet::TabletOptions& tablet_options,
    const uint64_t group_no = kDefaultGroupNo);

// Table factory for a docdb RocksDB instance: tablet block cache, table options from flags, and
// the docdb-aware bloom filter policy, which is only installed for the regular DB.
std::shared_ptr<rocksdb::TableFactory> CreateRocksDBTableFactory(
    const tablet::TabletOptions& tablet_options, StorageDbType db_type, rocksdb::Logger* info_log,
    rocksdb::BlockBasedTableOptions table_options = rocksdb::BlockBasedTableOptions());

// Called for each new SST file, so schema changes apply without reopening the DB.
using NumColumnsForPrefixBloomFilterProvider = std::function<std::optional<size_t>()>;

// Unlike CreateRocksDBTableFactory(), chooses the bloom filter for each new SST file.
std::shared_ptr<rocksdb::TableFactory> CreateTabletRegularDBTableFactory(
    const tablet::TabletOptions& tablet_options, rocksdb::Logger* info_log,
    rocksdb::BlockBasedTableOptions table_options,
    NumColumnsForPrefixBloomFilterProvider num_columns_for_prefix_filter);

// Base options plus log prefix and statistics, with options->table_factory left at the RocksDB
// default. Only for callers that cannot name the DB type: DestroyDB over both DBs, or a tool given
// an arbitrary path. Everything that opens a known DB uses InitRocksDBOptions.
void InitRocksDBOptionsWithoutTableFactory(
    rocksdb::Options* options, const std::string& log_prefix,
    const TabletId& tablet_id,
    const std::shared_ptr<rocksdb::Statistics>& statistics,
    const tablet::TabletOptions& tablet_options,
    const uint64_t group_no = kDefaultGroupNo);

void InitRocksDBOptions(
    rocksdb::Options* options, const std::string& log_prefix,
    const TabletId& tablet_id,
    const std::shared_ptr<rocksdb::Statistics>& statistics,
    const tablet::TabletOptions& tablet_options,
    StorageDbType db_type,
    rocksdb::BlockBasedTableOptions table_options = rocksdb::BlockBasedTableOptions(),
    const uint64_t group_no = kDefaultGroupNo);

// Sets logs prefix for RocksDB options. This will also reinitialize options->info_log.
void SetLogPrefix(rocksdb::Options* options, const std::string& log_prefix);

// Gets the configured size of the node-global RocksDB priority thread pool.
int32_t GetGlobalRocksDBPriorityThreadPoolSize();

// Gets the configured priority thread pool instance.
PriorityThreadPool* GetGlobalPriorityThreadPool();

// Class to edit RocksDB manifest w/o fully loading DB into memory.
class RocksDBPatcher {
 public:
  explicit RocksDBPatcher(const std::string& dbpath, const rocksdb::Options& options);
  ~RocksDBPatcher();

  // Loads DB into patcher.
  Status Load();

  // Set hybrid time filter for DB.
  Status SetHybridTimeFilter(std::optional<uint32_t> db_oid, HybridTime value);

  // Modify flushed frontier and clean up smallest/largest op id in per-SST file metadata.
  Status ModifyFlushedFrontier(
      const ConsensusFrontier& frontier, const CotableIdsMap& cotable_ids_map);

  // Update file sizes in manifest if actual file size was changed because of direct manipulation
  // with .sst files.
  // Like all other methods in this class it updates manifest file.
  Status UpdateFileSizes();

  // Returns true if at least one sst file contains a valid hybrid time filter
  // in its largest frontier.
  bool TEST_ContainsHybridTimeFilter();

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yb::docdb
