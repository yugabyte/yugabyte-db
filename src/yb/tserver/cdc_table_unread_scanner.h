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

#include <mutex>
#include <unordered_map>

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/util/background_task.h"
#include "yb/util/result.h"
#include "yb/util/status_fwd.h"

namespace yb::tserver {

class TSTabletManager;

// Finds how old the changes are that some replication slot has yet to read from the CDC tables, in
// the tablets of the CDC tables that this tserver leads. The master invalidates slots by it, see
// master::CdcsdkManager::InvalidateSlotsFarBehind.
//
// It looks every cdc_table_unread_scan_interval_ms, with one seek for each bucket of a tablet, and
// only in the CDC tables that the master names.
class CdcTableUnreadScanner {
 public:
  explicit CdcTableUnreadScanner(TSTabletManager& tablet_manager);
  ~CdcTableUnreadScanner();

  Status Init();
  void Shutdown();

  // By CDC table, the lowest restart time of the slots of its database. A table that is no longer
  // in it is not looked at or reported any more.
  void SetRestartTimes(std::unordered_map<TableId, HybridTime> restart_times) EXCLUDES(mutex_);

  // By CDC table, the lowest commit time found above its restart time.
  std::unordered_map<TableId, HybridTime> OldestUnreadTimes() const EXCLUDES(mutex_);

 private:
  void Scan() EXCLUDES(mutex_);

  // kInvalid if there is no unread change.
  Result<HybridTime> ScanTable(const TableId& cdc_table_id, HybridTime restart_time) const;

  TSTabletManager& tablet_manager_;
  BackgroundTask task_;

  mutable std::mutex mutex_;
  std::unordered_map<TableId, HybridTime> restart_times_ GUARDED_BY(mutex_);
  std::unordered_map<TableId, HybridTime> oldest_unread_times_ GUARDED_BY(mutex_);
};

}  // namespace yb::tserver
