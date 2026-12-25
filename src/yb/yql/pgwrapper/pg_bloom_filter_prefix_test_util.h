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

#include <string>
#include <utility>
#include <vector>

#include "yb/integration-tests/mini_cluster.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/util/logging_test_util.h"
#include "yb/util/result.h"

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
