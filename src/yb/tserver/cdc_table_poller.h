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

#include <atomic>
#include <deque>
#include <functional>
#include <optional>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/cdc_service.pb.h"

#include "yb/common/opid.h"

#include "yb/tserver/xcluster_poller.h"

#include "yb/util/locks.h"
#include "yb/util/monotime.h"

namespace yb {

namespace cdc {
class CDCServiceProxy;
class CDCStateTable;
}  // namespace cdc

namespace tserver {

// The explicit checkpoint that the poller of the sys catalog tablet sends. A walsender that
// streams the slot with transactional DDL reads the catalog as of a transaction's own intents,
// after the transaction has applied, and does so again from the slot's restart after a reconnect.
// So the checkpoint, which releases the intents and WAL of every transaction applied before it,
// stays at the newest op id whose polled changes all committed at or before the slot's restart
// time. The master holds the sys catalog's history at that time.
//
// At, and not only before: the restart time is the lowest record_id_commit_time of the slots, and
// a walsender resumes a slot after its record_id_commit_time. An acked slot has there the commit
// time of the last transaction its client flushed, and a slot never acked the time of its
// consistent snapshot, which has the changes that commit at that time.
class SysCatalogRetainedCheckpoint {
 public:
  // The poller starts at op_id with the given safe time. The CDC service skips the changes that
  // commit up to the safe time, which were polled before, so what is polled before the safe time
  // is reached counts as committed at it.
  void Start(const OpId& op_id, int64_t safe_hybrid_time);

  // The changes polled up to op_id. max_commit_time is the newest commit time of the changes that
  // the last poll returned, 0 if it returned none.
  void Polled(const OpId& op_id, uint64_t max_commit_time);

  // The checkpoint to send, given the slot's restart time.
  OpId Retain(uint64_t slot_restart_time);

 private:
  struct PolledCheckpoint {
    OpId op_id;
    // The newest commit time of the changes polled up to op_id.
    uint64_t max_commit_time;
  };
  // Oldest first, one per new max_commit_time.
  std::deque<PolledCheckpoint> polled_checkpoints_;
  uint64_t max_polled_commit_time_ = 0;
  OpId retained_op_id_;
};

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

  // Without table_ids, which the consumer knows.
  CdcTablePollerStats GetCdcTableStats() const EXCLUDES(stats_lock_);

 protected:
  // The replication errors are reported to the master per xCluster replication group, and this
  // poller belongs to none.
  void ReportReplicationError(ReplicationErrorPb error, const std::string& error_detail) override {}

  client::YBClient* GetChangesClient() override { return &local_client(); }

  Status PrepareGetChangesRequest(cdc::GetChangesRequestPB* req) override REQUIRES(data_mutex_);

  // With cdc_table_poller_local_get_changes, and for any tablet but the sys catalog, returns a
  // function that calls the CDC service of this tserver in process, without the tablet lookup of a
  // GetChangesRpc.
  std::function<void()> SendGetChangesRequest(
      client::YBClient* client, cdc::GetChangesRequestPB* req) override REQUIRES(data_mutex_);

  Status ProcessGetChangesResponseError(const cdc::GetChangesResponsePB& resp) override
      REQUIRES(data_mutex_);

  // True when the output client would write nothing for the response.
  bool CanSkipApply(const cdc::GetChangesResponsePB& resp) const override REQUIRES(data_mutex_);

  void ChangesApplied(const XClusterOutputClientResponse& response) override
      REQUIRES(data_mutex_);

  void CountApplyFailure(const Status& status) override;
  void CountPollFailure(const Status& status) override;

  ReceivedChanges GetReceivedChanges(const XClusterOutputClientResponse& response) const override;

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

  // GetChanges and the handling of its response run in this thread, a thread of the consumer's
  // pool, instead of on the CDC service's pool and the RPC callback pool. A LEADER_NOT_READY
  // response is retried after retry_delay_ms, doubling, until the deadline.
  void SendLocalGetChanges(
      const cdc::GetChangesRequestPB& req, CoarseTimePoint deadline, int64_t retry_delay_ms)
      EXCLUDES(data_mutex_);

  // The explicit checkpoint to send for the sys catalog tablet, see SysCatalogRetainedCheckpoint.
  OpId SysCatalogCheckpointToRetain() REQUIRES(data_mutex_);

  // Reads the restart time of the stream's slot from cdc_state, on a thread of the consumer's pool
  // and without data_mutex_, which a slow cdc_state would otherwise hold for each poll.
  void ReadSlotRestartTime() EXCLUDES(data_mutex_);

  // Sets next_request_ from cdc_state and start_position_, and schedules the first poll. Retries
  // with backoff until the read succeeds.
  void ReadStartingPoint() EXCLUDES(data_mutex_);

  // Sets the position in progress_ from next_request_, and adds what an apply wrote.
  void RecordProgress(uint64_t rows_written, uint64_t bytes_written)
      REQUIRES(data_mutex_) EXCLUDES(stats_lock_);

  // Counts a failure in progress_, and keeps its status as the last error unless it is OK.
  void RecordFailure(const Status& status, uint64_t CdcTablePollerProgress::*failures)
      EXCLUDES(stats_lock_);

  const std::string ts_uuid_;

  cdc::CDCStateTable& cdc_state_table_;

  const std::string stream_id_str_;

  // Calls the CDC service of this tserver in process.
  const std::shared_ptr<cdc::CDCServiceProxy> local_cdc_proxy_;

  // Set before the first poll.
  std::optional<NextRequest> next_request_ GUARDED_BY(data_mutex_);

  // Only used by ReadStartingPoint, which runs once at a time.
  uint32_t start_read_failures_ = 0;

  std::optional<cdc::CdcTablePollerPositionPB> start_position_ GUARDED_BY(data_mutex_);
  std::vector<TabletId> split_ancestor_tablet_ids_ GUARDED_BY(data_mutex_);

  bool applied_a_response_ GUARDED_BY(data_mutex_) = false;

  mutable simple_spinlock split_position_lock_;
  std::optional<cdc::CdcTablePollerPositionPB> split_position_ GUARDED_BY(split_position_lock_);
  const bool is_sys_catalog_;

  // Not under data_mutex_, which is held while the output client opens the CDC table: the
  // consumer reads the statistics of all its pollers with pollers_map_mutex_ held.
  mutable simple_spinlock stats_lock_;
  CdcTablePollerProgress progress_ GUARDED_BY(stats_lock_);

  // The rest is only used for the sys catalog tablet.
  SysCatalogRetainedCheckpoint retained_checkpoint_ GUARDED_BY(data_mutex_);
  // record_id_commit_time of the stream's slot entry in cdc_state. Only goes up.
  std::atomic<uint64_t> slot_restart_time_{0};
  std::atomic<bool> slot_restart_time_read_in_flight_{false};
  CoarseTimePoint next_slot_restart_time_read_ GUARDED_BY(data_mutex_);
};

}  // namespace tserver
}  // namespace yb
