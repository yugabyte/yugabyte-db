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

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "yb/integration-tests/mini_cluster.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/util/flags.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/result.h"
#include "yb/util/test_macros.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(ysql_yb_enable_prefix_columns_bloom_filter);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);

namespace yb::pgwrapper {

inline Result<std::pair<uint64_t, uint64_t>> BloomFilterCheckedAndUseful(
    MiniCluster* cluster, const TableId& table_id) {
  uint64_t checked = 0, useful = 0;
  for (const auto& peer : ListTableActiveTabletPeers(cluster, table_id)) {
    auto tablet = VERIFY_RESULT(peer->shared_tablet());
    const auto& stats = tablet->regulardb_statistics();
    checked += stats->getTickerCount(rocksdb::BLOOM_FILTER_CHECKED);
    useful += stats->getTickerCount(rocksdb::BLOOM_FILTER_USEFUL);
  }
  return std::make_pair(checked, useful);
}

// What each regular DB SST file of the table's active tablet peers says about its bloom filter.
inline Result<std::vector<rocksdb::test::SstFilterInfo>> RegularDBFileFilters(
    MiniCluster* cluster, const TableId& table_id) {
  std::vector<rocksdb::test::SstFilterInfo> result;
  for (const auto& peer : ListTableActiveTabletPeers(cluster, table_id)) {
    auto tablet = VERIFY_RESULT(peer->shared_tablet());
    for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
      result.push_back(VERIFY_RESULT(
          rocksdb::test::ReadSstFilterInfo(rocksdb::Env::Default(), file.BaseFilePath())));
    }
  }
  return result;
}

// "<filter_policy_name> [<fixedsizefilter entries>] <block or no block>".
inline std::string Describe(const rocksdb::test::SstFilterInfo& info) {
  return Format("$0 $1 $2", info.filter_policy_name, info.fixed_size_filter_entries,
                info.has_filter_block ? "block" : "no block");
}

// What an SST file with the given bloom filter shows.
inline std::string Expected(const std::string& filter) {
  return Describe(rocksdb::test::SstFilterInfo{
      .filter_policy_name = filter, .fixed_size_filter_entries = {filter},
      .has_filter_block = true});
}

class PgBloomFilterPrefixTest : public PgMiniTestBase {
 protected:
  static constexpr int kRowsPerFile = 100;
  static constexpr auto kRangeKey = "k1 ASC, k2 ASC, k3 ASC, k4 ASC";
  static constexpr auto kHashKey = "(k1, k2) HASH, k3 ASC, k4 ASC";

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = true;
    // SST files are written only by the test's flushes and compactions: no automatic compactions.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
    PgMiniTestBase::SetUp();
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  }

  size_t NumTabletServers() override { return 1; }

  // Only for tservers: YSQL still accepts the parameter, because its setting doesn't change.
  void SetFlag(bool value) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = value;
  }

  // A table with columns k1 to k4 and v. The value is the primary key's
  // yb_bloom_filter_prefix_columns.
  Status CreateSplitTable(const std::string& name, const std::string& key,
                          std::optional<int> value, const std::string& split) {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, k4 INT, v INT, PRIMARY KEY ($1) $2) $3", name,
        key, value ? Format("WITH (yb_bloom_filter_prefix_columns = $0)", *value) : "", split);
  }

  // The same with one tablet.
  Status CreateTable(
      const std::string& name, const std::string& key, std::optional<int> value) {
    return CreateSplitTable(
        name, key, value, key.find("HASH") != std::string::npos ? "SPLIT INTO 1 TABLETS" : "");
  }

  // Writes kRowsPerFile new rows, starting at batch * kRowsPerFile.
  Status Insert(const std::string& table, int batch) {
    return conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i / 1000, i / 100 % 10, i % 100, i, i "
        "FROM generate_series($1, $2) i",
        table, batch * kRowsPerFile, (batch + 1) * kRowsPerFile - 1);
  }

  Result<std::vector<tablet::TabletPeerPtr>> Peers(const std::string& table) {
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));
    auto peers = ListTableTabletPeers(cluster_.get(), table_id);
    SCHECK(!peers.empty(), IllegalState, Format("No tablet peers of $0", table));
    return peers;
  }

  // The bloom filters of the table's regular DB SST files, sorted.
  Result<std::vector<std::string>> Files(const std::string& table) {
    std::vector<std::string> result;
    for (const auto& info : VERIFY_RESULT(RegularDBFileFilters(
             cluster_.get(), VERIFY_RESULT(GetTableIDFromTableName(table))))) {
      result.push_back(Describe(info));
    }
    std::sort(result.begin(), result.end());
    return result;
  }

  // Flushes after the committed rows have left the intents DB, so the regular DB has them.
  Status Flush() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    return cluster_->FlushTablets();
  }

  Status Compact() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    return cluster_->CompactTablets();
  }

  // Writes one SST file of new rows into the table.
  Status WriteFile(const std::string& table, int batch) {
    RETURN_NOT_OK(Insert(table, batch));
    return Flush();
  }

  Result<std::pair<uint64_t, uint64_t>> CheckedAndUseful(const std::string& table) {
    return BloomFilterCheckedAndUseful(
        cluster_.get(), VERIFY_RESULT(GetTableIDFromTableName(table)));
  }

  std::unique_ptr<PGConn> conn_;
};

// Counts the bloom filter modes and the directions of scans, from their logs. Reads without options
// for key columns are not logged, so they are not counted, for example fetches by ybctid, which can
// be in variable mode. The mini cluster runs in the test's process.
class ScanModeCounter {
 public:
  ScanModeCounter() : old_level_(google::SetVLOGLevel("hybrid_scan_choices", 3)) {}

  ~ScanModeCounter() {
    google::SetVLOGLevel("hybrid_scan_choices", old_level_);
  }

  int64_t variable() { return variable_.GetEventCount(); }
  int64_t forward() { return forward_.GetEventCount(); }
  int64_t backward() { return backward_.GetEventCount(); }

 private:
  // HybridScanChoices::PrepareIterator() logs one line for each scan.
  StringWaiterLogSink variable_{"Bloom filter: kVariable, is_forward_scan"};
  StringWaiterLogSink forward_{"is_forward_scan: 1"};
  StringWaiterLogSink backward_{"is_forward_scan: 0"};
  const int old_level_;
};

} // namespace yb::pgwrapper
