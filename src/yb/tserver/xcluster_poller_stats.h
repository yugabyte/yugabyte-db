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

#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>
#include <boost/circular_buffer.hpp>

#include "yb/cdc/cdc_util.h"
#include "yb/cdc/xcluster_types.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"
#include "yb/gutil/thread_annotations.h"
#include "yb/util/monotime.h"
#include "yb/util/status.h"

namespace yb {

struct XClusterPollerStats {
  explicit XClusterPollerStats(const std::string& replication_group_id);
  explicit XClusterPollerStats(
      const xcluster::ProducerTabletInfo& producer_info,
      const xcluster::ConsumerTabletInfo& consumer_info);

  xcluster::ReplicationGroupId replication_group_id;
  std::string stream_id_str;
  TabletId producer_tablet_id;
  TableId consumer_table_id;
  TabletId consumer_tablet_id;
  std::string state;
  // Amount of data we received and processed per second, not accounting for delay between polls.
  double avg_throughput_kbps = 0;
  // Size of data that we received and processed successfully.
  double mbs_received = 0;
  uint64_t records_received = 0;
  uint64_t avg_poll_delay_ms = 0;
  uint64_t avg_get_changes_latency_ms = 0;
  uint64_t avg_apply_latency_ms = 0;
  int64_t received_index = 0;
  MonoTime last_poll_time;
  Status status;

  bool operator<(const XClusterPollerStats& rhs) const;
  void operator+=(const XClusterPollerStats& rhs);
  void operator/=(size_t divisor);
};

// What a CDC table poller keeps for its statistics besides the poll history. Kept whether or not
// enable_xcluster_stat_collection is set.
struct CdcTablePollerProgress {
  // Where the next GetChanges continues from. Invalid until the poller has read where to start
  // from cdc_state.
  OpId checkpoint = OpId::Invalid();
  // Every change of the tablet that commits up to it has been written to the CDC table. Invalid
  // while not known.
  HybridTime safe_time;
  // By the applies that succeeded. The bytes are the serialized size of the upserts.
  uint64_t rows_written = 0;
  uint64_t bytes_written = 0;
  // Since the poller started. The consumer starts a new poller when the tablet's leader changes.
  uint64_t poll_failures = 0;
  uint64_t apply_failures = 0;
  // Of the last failed poll or apply. Stays once the poller has recovered:
  // XClusterPollerStats::status is the one that the next successful poll clears.
  Status last_error;
  // Uninitialized if there was none.
  MonoTime last_error_time;
};

struct CdcTablePollerStats {
  explicit CdcTablePollerStats(XClusterPollerStats&& poll_stats) : poll(std::move(poll_stats)) {}

  // producer_tablet_id is the polled tablet and consumer_table_id the CDC table. The records and
  // bytes received are those of the GetChanges responses, of which only the row changes of the
  // polled tables are written.
  XClusterPollerStats poll;
  bool is_sys_catalog = false;
  // The polled tables that the tablet holds. Empty for the sys catalog tablet, which is polled
  // for the catalog tables of the stream.
  std::vector<TableId> table_ids;
  CdcTablePollerProgress progress;
};

// One internal stream, which is one database, as this tserver has it.
struct CdcTableStreamStats {
  std::string stream_id;
  NamespaceId namespace_id;
  TableId cdc_table_id;
  // Every table polled for the stream, on any tserver.
  std::vector<TableId> polled_table_ids;
  // Those of polled_table_ids with a tablet that this tserver polls.
  std::vector<TableId> locally_polled_table_ids;
  // Invalid while this tserver has none.
  HybridTime cdc_safe_time;
  HybridTime catalog_safe_time;
  // Those that this tserver runs.
  std::vector<CdcTablePollerStats> pollers;
};

struct CdcTableStats {
  uint64_t registry_version = 0;
  std::vector<CdcTableStreamStats> streams;
};

class PollStatsHistory {
 public:
  void RecordBeginPoll();
  void RecordEndGetChanges();
  void RecordBeginApplyChanges();
  void RecordEndApplyChanges();
  void RecordEndPoll(int num_records, int64_t received_index, size_t bytes_received);
  void SetError(const Status& error);
  void PopulateStats(XClusterPollerStats* stats) const;

 private:
  mutable std::shared_mutex mutex_;

  double mbs_received_ GUARDED_BY(mutex_) = 0;
  uint64_t records_received_ GUARDED_BY(mutex_) = 0;
  int64_t received_index_ GUARDED_BY(mutex_) = 0;
  MonoTime last_end_poll_time_ GUARDED_BY(mutex_);
  Status last_status_ GUARDED_BY(mutex_);

  struct CurrentPollInfo {
    MonoTime start_poll_time;
    MonoTime get_changes_completion_time;
    MonoTime start_apply_time;
    MonoTime end_apply_time;
  } current_poll_info_ GUARDED_BY(mutex_);

  struct PollStatEntry {
    MonoTime start_time;
    MonoDelta poll_delay;
    MonoDelta get_changes_latency;
    MonoDelta apply_latency;
    double kbs_received = 0;
  };

  constexpr static int kCircularBufferSize = 100;
  boost::circular_buffer<PollStatEntry> buffer_ GUARDED_BY(mutex_) =
      boost::circular_buffer<PollStatEntry>(kCircularBufferSize);
};

}  // namespace yb
