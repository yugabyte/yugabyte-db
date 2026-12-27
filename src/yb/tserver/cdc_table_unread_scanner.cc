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

#include "yb/tserver/cdc_table_unread_scanner.h"

#include "yb/cdc/cdc_table_columns.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"

DEFINE_RUNTIME_uint32(cdc_table_unread_scan_interval_ms, 60000,
    "How often a tserver looks for the oldest change that some replication slot has yet to read "
    "from a CDC table, while the slowest slot of the database has not moved for longer than "
    "cdc_table_max_slot_retention_secs.");

namespace yb::tserver {

namespace {

std::chrono::milliseconds ScanInterval() {
  // BackgroundTask takes 0 for never.
  return std::chrono::milliseconds(std::max(FLAGS_cdc_table_unread_scan_interval_ms, 1U));
}

}  // namespace

CdcTableUnreadScanner::CdcTableUnreadScanner(TSTabletManager& tablet_manager)
    : tablet_manager_(tablet_manager),
      task_([this] { Scan(); }, "tablet_server", "cdc_table_unread_scanner", ScanInterval()) {}

CdcTableUnreadScanner::~CdcTableUnreadScanner() = default;

Status CdcTableUnreadScanner::Init() { return task_.Init(); }

void CdcTableUnreadScanner::Shutdown() { task_.Shutdown(); }

void CdcTableUnreadScanner::SetRestartTimes(
    std::unordered_map<TableId, HybridTime> restart_times) {
  std::lock_guard lock(mutex_);
  std::erase_if(oldest_unread_times_, [&restart_times](const auto& entry) {
    return !restart_times.contains(entry.first);
  });
  restart_times_ = std::move(restart_times);
}

std::unordered_map<TableId, HybridTime> CdcTableUnreadScanner::OldestUnreadTimes() const {
  std::lock_guard lock(mutex_);
  return oldest_unread_times_;
}

void CdcTableUnreadScanner::Scan() {
  task_.SetInterval(ScanInterval());
  std::unordered_map<TableId, HybridTime> restart_times;
  {
    std::lock_guard lock(mutex_);
    restart_times = restart_times_;
  }
  for (const auto& [cdc_table_id, restart_time] : restart_times) {
    const auto time = ScanTable(cdc_table_id, restart_time);
    std::lock_guard lock(mutex_);
    if (!time.ok()) {
      // What was found before stands: the change is still there, or every slot has read it.
      YB_LOG_EVERY_N_SECS(WARNING, 60)
          << "Failed to look for unread changes in CDC table " << cdc_table_id << ": "
          << time.status();
    } else if (time->is_valid() && restart_times_.contains(cdc_table_id)) {
      oldest_unread_times_[cdc_table_id] = *time;
    } else {
      oldest_unread_times_.erase(cdc_table_id);
    }
  }
}

Result<HybridTime> CdcTableUnreadScanner::ScanTable(
    const TableId& cdc_table_id, HybridTime restart_time) const {
  auto result = HybridTime::kInvalid;
  for (const auto& peer : tablet_manager_.GetTabletPeersWithTableId(cdc_table_id)) {
    // The other replicas are looked at by their leaders.
    if (!peer->IsLeaderAndReady()) {
      continue;
    }
    const auto tablet = VERIFY_RESULT(peer->shared_tablet());
    const auto time = VERIFY_RESULT(
        tablet->FirstCdcTableCommitTimeAfter(restart_time, cdc::kCdcTableNumBuckets));
    if (time && (!result.is_valid() || *time < result)) {
      result = *time;
    }
  }
  return result;
}

}  // namespace yb::tserver
