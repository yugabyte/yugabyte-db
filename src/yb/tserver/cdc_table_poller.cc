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

#include "yb/tserver/cdc_table_poller.h"

#include "yb/ash/wait_state.h"

#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/client/client.h"

#include "yb/common/constants.h"
#include "yb/common/wire_protocol.h"

#include "yb/master/sys_catalog_constants.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/cdc_table_output_client.h"
#include "yb/tserver/xcluster_consumer.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"

DEFINE_RUNTIME_bool(cdc_table_poller_local_get_changes, true,
    "Whether a CDC table poller calls GetChanges on the CDC service of its own tserver in process, "
    "running the call and the handling of its response in the poller's own thread. When false, it "
    "sends a GetChangesRpc, which looks the tablet up in the meta cache.");

DEFINE_RUNTIME_bool(cdc_table_poller_skip_empty_apply, true,
    "Whether a CDC table poller skips the output client for a GetChanges response with nothing to "
    "write to the CDC table.");

// Off, a walsender that reconnects can no longer decode a transaction that mixes DDL and DML.
DEFINE_test_flag(bool, cdc_table_poller_retain_sys_catalog_at_slot_restart, true,
    "Whether the CDC table poller of the sys catalog tablet holds its checkpoint, and so the sys "
    "catalog's intents and WAL, at the restart time of the stream's replication slot, instead of "
    "at what it has written to the CDC table.");

DEFINE_RUNTIME_int32(cdc_table_poller_slot_restart_time_read_interval_ms, 1000,
    "How often the CDC table poller of the sys catalog tablet reads the restart time of the "
    "stream's replication slot from cdc_state.");

DECLARE_bool(cdc_enable_consistent_records);
DECLARE_int32(cdc_read_rpc_timeout_ms);
DECLARE_uint32(replication_failure_delay_exponent);
DECLARE_bool(TEST_xcluster_simulate_get_changes_response_error);

namespace yb::tserver {

namespace {

// The waits between the tries of a local GetChanges that the CDC service answers with
// LEADER_NOT_READY.
constexpr int64_t kLeaderNotReadyMinRetryDelayMs = 2;
constexpr int64_t kLeaderNotReadyMaxRetryDelayMs = 1000;

}  // namespace

void SysCatalogRetainedCheckpoint::Start(const OpId& op_id, int64_t safe_hybrid_time) {
  polled_checkpoints_.clear();
  retained_op_id_ = op_id;
  max_polled_commit_time_ = std::max<int64_t>(safe_hybrid_time, 0);
}

void SysCatalogRetainedCheckpoint::Polled(const OpId& op_id, uint64_t max_commit_time) {
  max_polled_commit_time_ = std::max(max_polled_commit_time_, max_commit_time);
  // Polls that bring no newer commit move the last entry instead of adding one, so an idle sys
  // catalog does not grow the queue.
  if (!polled_checkpoints_.empty() &&
      polled_checkpoints_.back().max_commit_time == max_polled_commit_time_) {
    polled_checkpoints_.back().op_id = op_id;
  } else {
    polled_checkpoints_.push_back({op_id, max_polled_commit_time_});
  }
}

OpId SysCatalogRetainedCheckpoint::Retain(uint64_t slot_restart_time) {
  // <=, see the class comment.
  while (!polled_checkpoints_.empty() &&
         polled_checkpoints_.front().max_commit_time <= slot_restart_time) {
    retained_op_id_ = polled_checkpoints_.front().op_id;
    polled_checkpoints_.pop_front();
  }
  return retained_op_id_;
}

CdcTablePoller::CdcTablePoller(
    const xcluster::ProducerTabletInfo& producer_tablet_info,
    const xcluster::ConsumerTabletInfo& consumer_tablet_info, const NamespaceId& namespace_id,
    ThreadPool* thread_pool, rpc::Rpcs* rpcs, client::YBClient& local_client,
    XClusterConsumer* xcluster_consumer, int64_t leader_term,
    std::function<int64_t(const TabletId&)> get_leader_term, const std::string& ts_uuid,
    cdc::CDCStateTable& cdc_state_table)
    : XClusterPoller(
          producer_tablet_info, consumer_tablet_info, namespace_id,
          /* auto_flags_version= */ nullptr, thread_pool, rpcs, local_client,
          /* source_client= */ nullptr, xcluster_consumer, leader_term, std::move(get_leader_term),
          /* is_automatic_mode= */ false, /* is_stream_paused= */ false, ts_uuid),
      ts_uuid_(ts_uuid),
      cdc_state_table_(cdc_state_table),
      stream_id_str_(producer_tablet_info.stream_id.ToString()),
      // The empty HostPort makes the proxy call the service of this tserver in process. If the
      // leader has moved, the CDC service forwards the call to it (serve_as_proxy).
      local_cdc_proxy_(
          std::make_shared<cdc::CDCServiceProxy>(&local_client.proxy_cache(), HostPort())),
      is_sys_catalog_(producer_tablet_info.tablet_id == master::kSysCatalogTabletId) {}

void CdcTablePoller::InitCdcTablePoller(
    rocksdb::RateLimiter* rate_limiter,
    std::optional<std::unordered_set<TableId>> published_table_ids,
    std::optional<cdc::CdcTablePollerPositionPB> start_position,
    std::vector<TabletId> split_ancestor_tablet_ids) {
  std::lock_guard l(data_mutex_);
  start_position_ = std::move(start_position);
  split_ancestor_tablet_ids_ = std::move(split_ancestor_tablet_ids);
  SetOutputClient(std::make_shared<CdcTableOutputClient>(
      this, GetConsumerTabletInfo().table_id, local_client(), rate_limiter,
      std::move(published_table_ids)));
}

Result<CdcTablePoller::NextRequest> CdcTablePoller::ReadCheckpointFromCdcState(
    const std::vector<TabletId>& split_ancestor_tablet_ids) {
  auto entry = VERIFY_RESULT(cdc_state_table_.TryFetchEntry(
      {GetProducerTabletInfo().tablet_id, GetProducerTabletInfo().stream_id},
      cdc::CDCStateTableEntrySelector().IncludeCheckpoint().IncludeCDCSDKSafeTime()));
  // The stream is created with a checkpoint for each of its tablets.
  SCHECK(
      entry && entry->checkpoint && entry->checkpoint->valid(), IllegalState,
      "No checkpoint in cdc_state for tablet $0 of stream $1", GetProducerTabletInfo().tablet_id,
      GetProducerTabletInfo().stream_id);

  NextRequest next;
  next.checkpoint.set_term(entry->checkpoint->term);
  next.checkpoint.set_index(entry->checkpoint->index);
  next.checkpoint.set_key("");
  next.checkpoint.set_write_id(0);
  if (entry->cdc_sdk_safe_time) {
    next.safe_hybrid_time = *entry->cdc_sdk_safe_time;
  }

  for (const auto& ancestor_tablet_id : split_ancestor_tablet_ids) {
    auto ancestor_entry = VERIFY_RESULT(cdc_state_table_.TryFetchEntry(
        {ancestor_tablet_id, GetProducerTabletInfo().stream_id},
        cdc::CDCStateTableEntrySelector().IncludeCheckpoint().IncludeCDCSDKSafeTime()));
    // The master deletes the row of a split tablet once both its children have been polled, and
    // the checkpoint is OpId::Max in a row that is being removed from the stream.
    if (!ancestor_entry || !ancestor_entry->checkpoint || !ancestor_entry->checkpoint->valid() ||
        *ancestor_entry->checkpoint == OpId::Max()) {
      continue;
    }
    // The tablet has a copy of the WAL of each of them, so their checkpoints are positions in its
    // own WAL. Everything up to them is in the CDC table: a row holds what a poller has applied.
    if (*ancestor_entry->checkpoint > OpId(next.checkpoint.term(), next.checkpoint.index())) {
      LOG_WITH_PREFIX(INFO) << "Polling from the checkpoint " << *ancestor_entry->checkpoint
                            << " of split tablet " << ancestor_tablet_id
                            << ", which is ahead of the tablet's own, "
                            << next.checkpoint.ShortDebugString();
      next.checkpoint.set_term(ancestor_entry->checkpoint->term);
      next.checkpoint.set_index(ancestor_entry->checkpoint->index);
    }
    if (ancestor_entry->cdc_sdk_safe_time) {
      next.safe_hybrid_time = std::max(
          next.safe_hybrid_time, static_cast<int64_t>(*ancestor_entry->cdc_sdk_safe_time));
    }
  }
  return next;
}

std::optional<cdc::CdcTablePollerPositionPB> CdcTablePoller::GetSplitPosition() const {
  std::lock_guard l(split_position_lock_);
  return split_position_;
}

void CdcTablePoller::StartPolling() {
  ScheduleFunc(BIND_FUNCTION_AND_ARGS(CdcTablePoller::ReadStartingPoint));
}

void CdcTablePoller::ReadStartingPoint() {
  std::vector<TabletId> split_ancestor_tablet_ids;
  {
    std::lock_guard l(data_mutex_);
    split_ancestor_tablet_ids = split_ancestor_tablet_ids_;
  }
  auto next = ReadCheckpointFromCdcState(split_ancestor_tablet_ids);
  if (!next.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Failed to read the checkpoint from cdc_state: " << next.status();
    CountPollFailure(next.status());
    start_read_failures_ =
        std::min(start_read_failures_ + 1, FLAGS_replication_failure_delay_exponent);
    ScheduleFuncWithDelay(
        int64_t{1} << start_read_failures_,
        BIND_FUNCTION_AND_ARGS(CdcTablePoller::ReadStartingPoint));
    return;
  }

  {
    std::lock_guard l(data_mutex_);
    if (start_position_) {
      // Either the tablet came out of a split. Its row in cdc_state is a copy of the parent's row
      // from when the split was registered, and the parent's poller has got further since. The
      // tablet has a copy of the parent's WAL, so this poller continues from where that one
      // stopped, or from its own row once that is ahead. Starting any later would skip the changes
      // that the parent's poller had not read yet when it was told about the split.
      //
      // Or its table was added to a publication, and the position is only a safe time, just below
      // the commit time of that change. The row in cdc_state is from before it, and the CDC service
      // leaves out the changes that commit up to the safe time of the request.
      const OpId start_op_id(start_position_->term(), start_position_->index());
      if (start_op_id > OpId(next->checkpoint.term(), next->checkpoint.index())) {
        next->checkpoint.set_term(start_op_id.term);
        next->checkpoint.set_index(start_op_id.index);
      }
      next->safe_hybrid_time =
          std::max(next->safe_hybrid_time, start_position_->safe_hybrid_time());
    }
    next_request_ = std::move(*next);
    LOG_WITH_PREFIX(INFO) << "Polling from checkpoint "
                          << next_request_->checkpoint.ShortDebugString() << ", safe time "
                          << next_request_->safe_hybrid_time
                          << (start_position_
                                  ? Format(", given the start position $0",
                                           start_position_->ShortDebugString())
                                  : "");
    if (is_sys_catalog_) {
      // From the checkpoint that the start position and the split ancestors give.
      retained_checkpoint_.Start(
          OpId::FromPB(next_request_->checkpoint), next_request_->safe_hybrid_time);
    }
    RecordProgress(/* rows_written= */ 0, /* bytes_written= */ 0);
  }
  SchedulePoll();
}

Status CdcTablePoller::PrepareGetChangesRequest(cdc::GetChangesRequestPB* req) {
  // Without consistent records the CDC service returns a tablet's changes in WAL order, and the
  // safe time of a response can be past a change that a later response returns. This poller
  // publishes that safe time, see ChangesApplied.
  SCHECK(
      FLAGS_cdc_enable_consistent_records, IllegalState,
      "The CDC table needs cdc_enable_consistent_records");
  SCHECK(next_request_, IllegalState, "Polling before the checkpoint has been read");

  req->set_stream_id(stream_id_str_);
  req->set_tablet_id(GetProducerTabletInfo().tablet_id);
  // Until the consumer moves this poller after a leader change, the old leader's CDC service
  // forwards the call to the new leader.
  req->set_serve_as_proxy(true);
  // The CDC table keeps the values undecoded, which is how the CDC service sends them to a
  // walsender, along with the attribute number and type that decoding needs.
  req->set_cdcsdk_request_source(cdc::CDCSDKRequestSource::WALSENDER);

  *req->mutable_from_cdc_sdk_checkpoint() = next_request_->checkpoint;
  req->set_safe_hybrid_time(next_request_->safe_hybrid_time);
  req->set_wal_segment_index(next_request_->wal_segment_index);
  req->set_max_index_in_sort_window(next_request_->max_index_in_sort_window);

  // Everything before the checkpoint has been written to the CDC table, so the stream no longer
  // needs it. The CDC service ignores the key and write id of an explicit checkpoint.
  auto* explicit_checkpoint = req->mutable_explicit_cdc_sdk_checkpoint();
  if (is_sys_catalog_ && FLAGS_TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart) {
    SysCatalogCheckpointToRetain().ToPB(explicit_checkpoint);
  } else {
    explicit_checkpoint->set_term(next_request_->checkpoint.term());
    explicit_checkpoint->set_index(next_request_->checkpoint.index());
    if (is_sys_catalog_) {
      // Retains nothing, and starts from here if the flag is turned on again.
      retained_checkpoint_.Start(
          OpId::FromPB(next_request_->checkpoint), next_request_->safe_hybrid_time);
    }
  }
  if (next_request_->safe_hybrid_time >= 0) {
    explicit_checkpoint->set_snapshot_time(next_request_->safe_hybrid_time);
  }
  // The CDC service writes the checkpoint to cdc_state only every
  // cdc_state_checkpoint_update_interval_ms. Have it written right away for the position this
  // poller starts from. For a child of a split that is the position inherited from its parent,
  // which a later poller of the tablet must not fall behind, and the write is also what tells the
  // master that the child has been polled, so that it can delete the parent.
  req->set_force_update_cdc_state_checkpoint(!applied_a_response_);

  // Set for every tablet: it is what tells the CDC service that the replica identities come with
  // the request. The catalog tables have none to send, and nothing bounds their poller: it is the
  // one whose progress the bound of the others follows.
  auto* options = req->mutable_cdc_table_options();
  if (GetProducerTabletInfo().tablet_id != master::kSysCatalogTabletId) {
    xcluster_consumer()->FillCdcTableGetChangesOptions(
        GetProducerTabletInfo().stream_id, GetProducerTabletInfo().tablet_id, options);
  } else {
    options->set_sys_catalog_poller_ts_uuid(ts_uuid_);
    Status status;
    std::pair<const std::string&, Status&> ts_uuid_and_status{ts_uuid_, status};
    TEST_SYNC_POINT_CALLBACK("CdcTablePoller::PollSysCatalog", &ts_uuid_and_status);
    RETURN_NOT_OK(status);
  }
  return Status::OK();
}

OpId CdcTablePoller::SysCatalogCheckpointToRetain() {
  const auto now = CoarseMonoClock::now();
  if (now >= next_slot_restart_time_read_ && !slot_restart_time_read_in_flight_.exchange(true)) {
    next_slot_restart_time_read_ =
        now + FLAGS_cdc_table_poller_slot_restart_time_read_interval_ms * 1ms;
    // Until the read is done, the poller retains as of the restart time it read before, which
    // retains more.
    ScheduleFunc(BIND_FUNCTION_AND_ARGS(CdcTablePoller::ReadSlotRestartTime));
  }
  return retained_checkpoint_.Retain(slot_restart_time_.load(std::memory_order_acquire));
}

void CdcTablePoller::ReadSlotRestartTime() {
  // Only one read is in flight, so nothing else writes slot_restart_time_ meanwhile.
  auto se = ScopeExit([this] { slot_restart_time_read_in_flight_.store(false); });
  auto entry = cdc_state_table_.TryFetchEntry(
      {kCDCSDKSlotEntryTabletId, GetProducerTabletInfo().stream_id},
      cdc::CDCStateTableEntrySelector().IncludeRecordIdCommitTime());
  if (!entry.ok()) {
    // Keeps the previous restart time, which retains more.
    YB_LOG_EVERY_N_SECS(WARNING, 60) << LogPrefix() << "Failed to read the slot restart time: "
                                     << entry.status();
    return;
  }
  if (*entry && (*entry)->record_id_commit_time &&
      *(*entry)->record_id_commit_time > slot_restart_time_.load(std::memory_order_relaxed)) {
    slot_restart_time_.store(*(*entry)->record_id_commit_time, std::memory_order_release);
  }
}

std::function<void()> CdcTablePoller::SendGetChangesRequest(
    client::YBClient* client, cdc::GetChangesRequestPB* req) {
  // No tserver hosts the sys catalog tablet: a local call would only be forwarded to the master.
  if (!FLAGS_cdc_table_poller_local_get_changes || is_sys_catalog_) {
    return XClusterPoller::SendGetChangesRequest(client, req);
  }
  // DoPoll calls this before req goes out of scope.
  return [this, req] {
    SendLocalGetChanges(
        *req, CoarseMonoClock::now() + FLAGS_cdc_read_rpc_timeout_ms * 1ms,
        kLeaderNotReadyMinRetryDelayMs);
  };
}

void CdcTablePoller::SendLocalGetChanges(
    const cdc::GetChangesRequestPB& req, CoarseTimePoint deadline, int64_t retry_delay_ms) {
  auto resp = std::make_shared<cdc::GetChangesResponsePB>();
  rpc::RpcController controller;
  controller.set_deadline(deadline);
  // The handler runs in this thread and responds before the call returns, unless it forwards the
  // call to a new leader, which this thread then waits for.
  controller.set_force_local_calls_in_curr_thread(true);
  xcluster_consumer()->cdc_table_poller_metrics().local_get_changes->Increment();
  SET_WAIT_STATUS(XCluster_WaitingForGetChanges);
  auto status = local_cdc_proxy_->GetChanges(req, resp.get(), &controller);
  // The CDC service answers LEADER_NOT_READY when its GetChanges semaphore is full or the leader
  // of the tablet is not ready yet. A GetChangesRpc retries it until its deadline, without a poll
  // failure, and so does this. The delay runs on the reactor and holds no thread. The retry then
  // runs in a thread of the consumer's pool.
  if (status.ok() && resp->has_error() &&
      resp->error().code() == cdc::CDCErrorPB::LEADER_NOT_READY &&
      CoarseMonoClock::now() + retry_delay_ms * 1ms < deadline) {
    VLOG_WITH_PREFIX(2) << "Retrying GetChanges in " << retry_delay_ms
                        << " ms: " << resp->error().ShortDebugString();
    ScheduleFuncWithDelay(
        retry_delay_ms,
        BIND_FUNCTION_AND_ARGS(
            CdcTablePoller::SendLocalGetChanges, req, deadline,
            std::min(retry_delay_ms * 2, kLeaderNotReadyMaxRetryDelayMs)));
    return;
  }
  HandleGetChangesResponse(std::move(status), std::move(resp));
}

bool CdcTablePoller::CanSkipApply(const cdc::GetChangesResponsePB& resp) const {
  if (!FLAGS_cdc_table_poller_skip_empty_apply ||
      // InitCdcTablePoller sets it.
      static_cast<const CdcTableOutputClient&>(*output_client()).NeedsApply(resp)) {
    return false;
  }
  xcluster_consumer()->cdc_table_poller_metrics().skipped_applies->Increment();
  return true;
}

Status CdcTablePoller::ProcessGetChangesResponseError(const cdc::GetChangesResponsePB& resp) {
  if (PREDICT_FALSE(FLAGS_TEST_xcluster_simulate_get_changes_response_error)) {
    return STATUS(IllegalState, "Failed by TEST_xcluster_simulate_get_changes_response_error");
  }
  if (resp.has_error() && resp.error().code() == cdc::CDCErrorPB::TABLET_SPLIT) {
    // The CDC service says so as soon as the tablet is marked split, wherever this poller is in
    // the tablet's WAL, and returns nothing more for the tablet. The changes this poller has not
    // read are read from the children. Until the master has replaced the tablet with them, this
    // poller stays, failing with backoff: its safe time is what keeps the CDC safe time of the
    // database from passing those changes.
    DCHECK(next_request_);
    std::lock_guard l(split_position_lock_);
    if (!split_position_) {
      split_position_.emplace();
      split_position_->set_term(next_request_->checkpoint.term());
      split_position_->set_index(next_request_->checkpoint.index());
      split_position_->set_safe_hybrid_time(next_request_->safe_hybrid_time);
      LOG_WITH_PREFIX(INFO) << "The tablet has been split. Its children continue from "
                            << split_position_->ShortDebugString();
    }
    return STATUS_FORMAT(
        TryAgain, "Tablet $0 has been split, waiting for the pollers of its children to take over",
        GetProducerTabletInfo().tablet_id);
  }
  if (resp.has_error()) {
    LOG_WITH_PREFIX(WARNING) << "GetChanges failed: code="
                             << cdc::CDCErrorPB::Code_Name(resp.error().code())
                             << ", status=" << resp.error().status().ShortDebugString();
    auto status = StatusFromPB(resp.error().status());
    return status.ok() ? STATUS(InternalError, "GetChanges failed without a status") : status;
  }
  SCHECK(resp.has_cdc_sdk_checkpoint(), NotFound, "GetChanges response has no checkpoint");
  return Status::OK();
}

void CdcTablePoller::ChangesApplied(const XClusterOutputClientResponse& response) {
  const auto& resp = *response.get_changes_response;
  DCHECK(next_request_);
  NextRequest next;
  next.checkpoint = resp.cdc_sdk_checkpoint();
  // snapshot_time is not used when streaming changes.
  next.checkpoint.clear_snapshot_time();
  // The CDC service returns only changes that commit after the safe time of the request, so it
  // must not go back.
  next.safe_hybrid_time =
      resp.has_safe_hybrid_time() ? resp.safe_hybrid_time() : next_request_->safe_hybrid_time;
  next.wal_segment_index = resp.wal_segment_index();
  next.max_index_in_sort_window = resp.max_index_in_sort_window();
  next_request_ = std::move(next);
  applied_a_response_ = true;
  // Both are 0 for a response whose apply was skipped.
  RecordProgress(response.processed_record_count, response.written_bytes);

  if (is_sys_catalog_) {
    uint64_t max_commit_time = 0;
    for (const auto& record : resp.cdc_sdk_proto_records()) {
      const auto& row_message = record.row_message();
      if (row_message.op() != cdc::RowMessage::SAFEPOINT && row_message.has_commit_time()) {
        max_commit_time = std::max(max_commit_time, row_message.commit_time());
      }
    }
    retained_checkpoint_.Polled(OpId::FromPB(next_request_->checkpoint), max_commit_time);
  }

  // The CDC service has returned every change of this tablet that commits up to this time, since
  // it skips the changes that commit up to the safe time of the next request. All of them are in
  // the CDC table now. A transaction that is returned in parts does not move the time past its
  // commit time before its last part. The consumer reports the time to the master, see
  // XClusterConsumer::FillCdcTableSafeTimeReport.
  if (next_request_->safe_hybrid_time > 0) {
    UpdateSafeTime(HybridTime(static_cast<uint64_t>(next_request_->safe_hybrid_time)));
  }
}

void CdcTablePoller::CountApplyFailure(const Status& status) {
  xcluster_consumer()->cdc_table_poller_metrics().apply_failures->Increment();
  RecordFailure(status, &CdcTablePollerProgress::apply_failures);
}

void CdcTablePoller::CountPollFailure(const Status& status) {
  xcluster_consumer()->cdc_table_poller_metrics().poll_failures->Increment();
  RecordFailure(status, &CdcTablePollerProgress::poll_failures);
}

void CdcTablePoller::RecordFailure(
    const Status& status, uint64_t CdcTablePollerProgress::*failures) {
  std::lock_guard l(stats_lock_);
  ++(progress_.*failures);
  if (!status.ok()) {
    progress_.last_error = status;
    progress_.last_error_time = MonoTime::Now();
  }
}

void CdcTablePoller::RecordProgress(uint64_t rows_written, uint64_t bytes_written) {
  std::lock_guard l(stats_lock_);
  progress_.checkpoint = OpId::FromPB(next_request_->checkpoint);
  progress_.safe_time = next_request_->safe_hybrid_time > 0
      ? HybridTime(static_cast<uint64_t>(next_request_->safe_hybrid_time))
      : HybridTime::kInvalid;
  progress_.rows_written += rows_written;
  progress_.bytes_written += bytes_written;
}

auto CdcTablePoller::GetReceivedChanges(const XClusterOutputClientResponse& response) const
    -> ReceivedChanges {
  // A CDCSDK response has its records and its checkpoint in fields of their own, and the output
  // client does not set last_applied_op_id.
  const auto& resp = *response.get_changes_response;
  ReceivedChanges received;
  received.num_records = resp.cdc_sdk_proto_records_size();
  received.index = resp.cdc_sdk_checkpoint().index();
  if (received.num_records > 0) {
    received.bytes = resp.ByteSizeLong();
  }
  return received;
}

CdcTablePollerStats CdcTablePoller::GetCdcTableStats() const {
  CdcTablePollerStats stats(GetStats());
  stats.is_sys_catalog = is_sys_catalog_;
  std::lock_guard l(stats_lock_);
  stats.progress = progress_;
  return stats;
}

}  // namespace yb::tserver
