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

#include <optional>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/cdc_service.pb.h"

#include "yb/tserver/xcluster_poller.h"

#include "yb/util/locks.h"

namespace yb {

namespace cdc {
class CDCStateTable;
}  // namespace cdc

namespace tserver {

// Polls the CDCSDK changes of one tablet of this universe and writes them to the CDC table of
// the tablet's database (see CdcTableOutputClient).
//
// It reuses the loop of the xCluster poller: GetChanges, apply, and only then the next GetChanges,
// which acknowledges the applied changes to the CDC service. It differs in what it polls: a CDCSDK
// stream, through this tserver's own client. For a tablet whose leader is on this tserver, which
// is where the consumer runs the poller, GetChanges is an in-process call.
class CdcTablePoller : public XClusterPoller {
 public:
  CdcTablePoller(
      const xcluster::ProducerTabletInfo& producer_tablet_info,
      const xcluster::ConsumerTabletInfo& consumer_tablet_info, const NamespaceId& namespace_id,
      ThreadPool* thread_pool, rpc::Rpcs* rpcs, client::YBClient& local_client,
      XClusterConsumer* xcluster_consumer, int64_t leader_term,
      std::function<int64_t(const TabletId&)> get_leader_term, const std::string& ts_uuid,
      cdc::CDCStateTable& cdc_state_table);

  // Changes of tables other than published_table_ids are not written. nullopt writes all.
  // For start_position and split_ancestor_tablet_ids see CdcTableTabletStartPB.
  void InitCdcTablePoller(
      rocksdb::RateLimiter* rate_limiter,
      std::optional<std::unordered_set<TableId>> published_table_ids,
      std::optional<cdc::CdcTablePollerPositionPB> start_position,
      std::vector<TabletId> split_ancestor_tablet_ids);

  // Reads where to start from cdc_state, then polls. The read blocks, so it is not done while
  // preparing a GetChanges, which runs with data_mutex_ held.
  void StartPolling();

  // Set once the CDC service has told this poller that its tablet has been split: what this poller
  // has applied, which is where the pollers of the two children have to continue from.
  std::optional<cdc::CdcTablePollerPositionPB> GetSplitPosition() const
      EXCLUDES(split_position_lock_);

 protected:
  // The replication errors are reported to the master per xCluster replication group, and this
  // poller belongs to none.
  void ReportReplicationError(ReplicationErrorPb error, const std::string& error_detail) override {}

  client::YBClient* GetChangesClient() override { return &local_client(); }

  Status PrepareGetChangesRequest(cdc::GetChangesRequestPB* req) override REQUIRES(data_mutex_);

  Status ProcessGetChangesResponseError(const cdc::GetChangesResponsePB& resp) override
      REQUIRES(data_mutex_);

  void ChangesApplied(const XClusterOutputClientResponse& response) override
      REQUIRES(data_mutex_);

  void CountApplyFailure() override;
  void CountPollFailure() override;

 private:
  // Where the next GetChanges continues from. All of it comes from the previous response.
  struct NextRequest {
    cdc::CDCSDKCheckpointPB checkpoint;
    // -1 when not known.
    int64_t safe_hybrid_time = -1;
    int32_t wal_segment_index = 0;
    int64_t max_index_in_sort_window = 0;
  };

  // The checkpoint the stream has in cdc_state for the tablet: where the last poller got to, or
  // where the stream starts. For a tablet that came out of a split, the furthest of that and of
  // the checkpoints of the tablets it descends from.
  Result<NextRequest> ReadCheckpointFromCdcState(
      const std::vector<TabletId>& split_ancestor_tablet_ids);

  // Sets next_request_ from cdc_state and start_position_, and schedules the first poll. Retries
  // with backoff until the read succeeds.
  void ReadStartingPoint() EXCLUDES(data_mutex_);

  cdc::CDCStateTable& cdc_state_table_;

  // Set before the first poll.
  std::optional<NextRequest> next_request_ GUARDED_BY(data_mutex_);

  // Only used by ReadStartingPoint, which runs once at a time.
  uint32_t start_read_failures_ = 0;

  std::optional<cdc::CdcTablePollerPositionPB> start_position_ GUARDED_BY(data_mutex_);
  std::vector<TabletId> split_ancestor_tablet_ids_ GUARDED_BY(data_mutex_);

  bool applied_a_response_ GUARDED_BY(data_mutex_) = false;

  mutable simple_spinlock split_position_lock_;
  std::optional<cdc::CdcTablePollerPositionPB> split_position_ GUARDED_BY(split_position_lock_);
};

}  // namespace tserver
}  // namespace yb
