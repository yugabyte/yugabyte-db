// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/tserver/remote_bootstrap_session.h"

#include "yb/ash/wait_state.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/log.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/consensus_frontier.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/type_traits.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/remote_bootstrap_snapshots.h"

#include "yb/util/debug-util.h"
#include "yb/util/env_util.h"
#include "yb/util/fault_injection.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/trace.h"

DECLARE_uint64(rpc_max_message_size);
DECLARE_int64(remote_bootstrap_rate_limit_bytes_per_sec);
DECLARE_bool(enable_flush_retryable_requests);
DECLARE_int32(log_min_segments_to_retain);

DEFINE_test_flag(int32, rbs_sleep_after_taking_metadata_ms, 0,
    "Sleep after tablet metadata was taken during remote boostrap session init.");

DEFINE_test_flag(bool, rbs_pause_after_wal_trim, false,
    "Pause between computing the WAL segments to ship and moving the session's log "
    "anchor to the front of that plan, to exercise the window in which a concurrent "
    "GC pass could otherwise reclaim a segment the plan keeps.");

DEFINE_RUNTIME_int32(rbs_init_max_number_of_retries, 5,
    "Max number of retries during remote bootstrap session initialisation, "
    "when metadata before and after checkpoint does not match. "
    "0 - to disable retry logic.");
DEFINE_RUNTIME_bool(rbs_skip_stream_incremental_wal, true,
    "When true, remote bootstrap serves WAL only up to the session's snapshot "
    "boundary and leaves post-snapshot catch-up to UpdateConsensus.");
TAG_FLAG(rbs_skip_stream_incremental_wal, advanced);

DEFINE_RUNTIME_bool(local_catalog_serve_copy_sessions, true,
    "Whether this master serves remote bootstrap sessions for the tservers' local copies of the "
    "system catalog. When false, such sessions are refused.");

DEFINE_RUNTIME_uint64(local_catalog_copy_preflush_min_interval_ms, 10000,
    "A local catalog copy session flushes the system catalog tablet before its checkpoint, unless "
    "another copy session did so within this many milliseconds.");

DEFINE_RUNTIME_uint64(local_catalog_noncopy_checkpoint_wait_ms, 2000,
    "How long a remote bootstrap session that is not for a local catalog copy waits for a copy "
    "checkpoint that holds the checkpoint lock. The wait ends at least 500 ms before the "
    "session's RPC deadline.");

DEFINE_test_flag(bool, local_catalog_pause_after_preflush, false,
    "A local catalog copy session pauses after its pre-flush, before its checkpoint.");

DEFINE_test_flag(bool, local_catalog_settle_op_below_frontier, false,
    "A local catalog copy session answers a settle op id one index below the intents frontier.");

DEFINE_test_flag(bool, local_catalog_drop_checkpoint_regular_frontier, false,
    "A local catalog copy session treats its regular checkpoint as having no flushed frontier.");

DEFINE_test_flag(bool, rbs_fail_checkpoint, false,
    "Fail all attempts to checkpoint data when retries still exist.");


namespace yb {
namespace tserver {

using std::shared_ptr;
using std::vector;
using std::string;

using consensus::MinimumOpId;
using tablet::RaftGroupMetadataPtr;
using tablet::TabletPeer;

const std::string kRetryableRequestsFileName = "retryable_requests";

RemoteBootstrapSession::RemoteBootstrapSession(
    const std::shared_ptr<TabletPeer>& tablet_peer, std::string session_id,
    std::string requestor_uuid, const std::atomic<int>* nsessions,
    const scoped_refptr<RemoteBootstrapAnchorClient>& rbs_anchor_client)
    : tablet_peer_(tablet_peer),
      session_id_(std::move(session_id)),
      requestor_uuid_(std::move(requestor_uuid)),
      nsessions_(nsessions),
      rbs_anchor_client_(rbs_anchor_client) {
  AddSource<RemoteBootstrapSnapshotsSource>();
}

RemoteBootstrapSession::~RemoteBootstrapSession() {
  WARN_NOT_OK(UnregisterRemotelogAnchor(),
              Format("$0Couldn't unregister remote log anchor session", LogPrefix()));

  // No lock taken in the destructor, should only be 1 thread with access now.
  CHECK_OK(UnregisterAnchorIfNeededUnlocked());
  RemoveCheckpointDir();
}

Status RemoteBootstrapSession::SetInitialCommittedState() {
  auto consensus = VERIFY_RESULT_PREPEND(
      tablet_peer_->GetConsensus(), "Unable to initialize remote bootstrap session");
  initial_committed_cstate_ = consensus->ConsensusState(consensus::CONSENSUS_CONFIG_COMMITTED);
  return Status::OK();
}

const std::string RemoteBootstrapSession::kCheckpointsDir = "checkpoints";

Status RemoteBootstrapSession::InitSnapshotTransferSession() {
  // Take locks to support re-initialization of the same session.
  std::lock_guard lock(mutex_);

  RETURN_NOT_OK(ReadSuperblockFromDisk());
  RETURN_NOT_OK(GetRunningTablet());
  RETURN_NOT_OK(InitSources());

  start_time_ = MonoTime::Now();

  return Status::OK();
}

namespace {

// When this process started the last pre-flush for a local catalog copy session that did not fail,
// in microseconds of CoarseMonoClock. 0 if never.
std::atomic<int64_t> last_copy_preflush_us{0};

int64_t CoarseNowUs() {
  return ToMicroseconds(CoarseMonoClock::Now().time_since_epoch());
}

std::optional<OpId> FrontierOpId(const storage::UserFrontierPtr& frontier) {
  if (!frontier) {
    return std::nullopt;
  }
  return down_cast<const docdb::ConsensusFrontier&>(*frontier).op_id();
}

} // namespace

Status RemoteBootstrapSession::RefuseCopy(Status status, LocalCatalogCopyRefusal refusal) {
  copy_refusal_ = refusal;
  LOG_WITH_PREFIX(INFO) << "Refused local catalog copy session: " << status;
  return status;
}

Status RemoteBootstrapSession::CheckLocalCatalogCopyAllowed() {
  if (!FLAGS_local_catalog_serve_copy_sessions) {
    return RefuseCopy(STATUS(IllegalState, "Local catalog copy sessions are not served"));
  }
  auto tablet = VERIFY_RESULT(GetRunningTablet());
  // A transaction not yet loaded would look finished.
  auto* participant = tablet->transaction_participant();
  if (!participant || !participant->AllTransactionsLoaded()) {
    return RefuseCopy(STATUS(IllegalState, "Transactions are not loaded yet"));
  }
  if (tablet->snapshots().RestoreSysCatalogPending()) {
    return RefuseCopy(
        STATUS(IllegalState, "A system catalog restore is pending"),
        LocalCatalogCopyRefusal::kRestorePending);
  }
  return Status::OK();
}

Status RemoteBootstrapSession::PreFlushForLocalCatalogCopy() {
  const auto now_us = CoarseNowUs();
  auto last_us = last_copy_preflush_us.load(std::memory_order_acquire);
  const auto min_interval_us =
      static_cast<int64_t>(FLAGS_local_catalog_copy_preflush_min_interval_ms) * 1000;
  if (last_us != 0 && now_us - last_us < min_interval_us) {
    return Status::OK();
  }
  if (!last_copy_preflush_us.compare_exchange_strong(last_us, now_us)) {
    // Another copy session started a pre-flush just now.
    return Status::OK();
  }
  auto tablet_result = GetRunningTablet();
  // Only shrinks the window between the intents and regular frontiers.
  auto status = tablet_result.ok()
      ? (*tablet_result)->Flush(
            tablet::FlushMode::kSync, tablet::FlushFlags::kAllDbs,
            rocksdb::FlushReason::kCheckpointCreation)
      : tablet_result.status();
  if (!status.ok()) {
    // The next copy session flushes instead of skipping its pre-flush.
    auto expected_us = now_us;
    last_copy_preflush_us.compare_exchange_strong(expected_us, last_us);
  }
  return status;
}

Status RemoteBootstrapSession::CompleteLocalCatalogCheckpoint() {
  const auto intents_op_id = FrontierOpId(checkpoint_intents_frontier_);
  auto regular_op_id = FrontierOpId(checkpoint_regular_frontier_);
  if (PREDICT_FALSE(FLAGS_TEST_local_catalog_drop_checkpoint_regular_frontier)) {
    regular_op_id.reset();
  }
  // A DB that never recorded a frontier could hold unflushed writes of any age, so no start
  // position is safe. An answer without both frontiers would read as a master that does not serve
  // copy sessions.
  if (!intents_op_id || !regular_op_id) {
    return RefuseCopy(STATUS_FORMAT(
        IllegalState, "Checkpoint has no flushed frontier, intents: $0, regular: $1",
        intents_op_id, regular_op_id));
  }
  // The reads of the Raft state below wait for a restore or snapshot apply that has begun.
  auto tablet = VERIFY_RESULT(GetRunningTablet());
  if (tablet->snapshots().RestoreSysCatalogPending()) {
    return RefuseCopy(
        STATUS(IllegalState, "A system catalog restore is pending"),
        LocalCatalogCopyRefusal::kRestorePending);
  }
  if (tablet->snapshots().SnapshotCreationWaiting()) {
    return RefuseCopy(
        STATUS(IllegalState, "A snapshot creation is waiting"),
        LocalCatalogCopyRefusal::kSnapshotWaiting);
  }
  auto consensus = VERIFY_RESULT(tablet_peer_->GetRaftConsensus());
  // The copy starts at the intents frontier, so the log must hold the entry there.
  auto entry_op_id = consensus->LookupOpId(intents_op_id->index);
  if (!entry_op_id.ok() || *entry_op_id != *intents_op_id) {
    return RefuseCopy(STATUS_FORMAT(
        IllegalState, "Log does not hold the intents frontier $0: $1", *intents_op_id,
        entry_op_id));
  }
  auto& checkpoint = local_catalog_checkpoint_.emplace();
  checkpoint.intents_op_id = *intents_op_id;
  checkpoint.regular_op_id = *regular_op_id;
  checkpoint.open_transaction_ids =
      tablet->transaction_participant()->GetTransactionsWithoutApplyOpId();
  // Read after the open set: every transaction not in it had its APPLY, if any, applied by now.
  checkpoint.settle_op_id = consensus->GetLastAppliedOpId();
  if (PREDICT_FALSE(FLAGS_TEST_local_catalog_settle_op_below_frontier)) {
    checkpoint.settle_op_id = OpId(intents_op_id->term, intents_op_id->index - 1);
  }
  LOG_WITH_PREFIX(INFO)
      << "Local catalog copy checkpoint: intents " << checkpoint.intents_op_id << ", regular "
      << checkpoint.regular_op_id << ", settle " << checkpoint.settle_op_id << ", "
      << checkpoint.open_transaction_ids.size() << " open transactions";
  return Status::OK();
}

Result<OpId> RemoteBootstrapSession::CreateSnapshot(int retry) {
  // Read the SuperBlock from disk.
  RETURN_NOT_OK(ReadSuperblockFromDisk());
  if (retry == 0 && FLAGS_TEST_rbs_sleep_after_taking_metadata_ms > 0) {
    LOG_WITH_PREFIX(INFO) << "TEST: Sleeping after taking tablet metadata";
    std::this_thread::sleep_for(
        std::chrono::milliseconds(FLAGS_TEST_rbs_sleep_after_taking_metadata_ms));
  }

  if (!tablet_peer_->log_available()) {
    return STATUS(IllegalState, "Tablet is not running (log is uninitialized)");
  }
  // Get the latest opid in the log at this point in time so we can re-anchor.
  auto last_logged_opid = tablet_peer_->GetLatestLogEntryOpId();

  auto tablet = VERIFY_RESULT(GetRunningTablet());

  // Bail out with a terminal (non-TryAgain) status once the tablet starts shutting down. Otherwise
  // CreateCheckpoint below keeps failing with TryAgain -- its read operation cannot be acquired
  // because the pending-op counter is disabled (but not yet stopped) while StartShutdownStorages
  // drains ops -- and the caller's retry loop would spin until the RPC times out, wedging tablet
  // shutdown. See issue #32211.
  if (tablet->IsShutdownRequested()) {
    auto status =
        STATUS(ShutdownInProgress, "Tablet is shutting down, aborting checkpoint creation");
    return for_local_catalog_copy_ ? RefuseCopy(status) : status;
  }

  MonoTime now = MonoTime::Now();
  auto* kv_store = tablet_superblock_.mutable_kv_store();
  const auto checkpoints_dir = JoinPathSegments(kv_store->rocksdb_dir(), kCheckpointsDir);

  auto session_checkpoint_dir = std::to_string(last_logged_opid.index) + "_" + now.ToString();
  checkpoint_dir_ = JoinPathSegments(checkpoints_dir, session_checkpoint_dir);

  // Clear any previous RocksDB files in the superblock. Each session should create a new list
  // based the checkpoint directory files.
  kv_store->clear_rocksdb_files();
  tablet::TryLockCheckpointOptions try_lock_options;
  auto checkpoint_refusal = tablet::CopyCheckpointRefusal::kNone;
  if (for_local_catalog_copy_) {
    try_lock_options.for_local_catalog_copy = true;
    try_lock_options.refusal = &checkpoint_refusal;
    try_lock_options.intents_frontier = &checkpoint_intents_frontier_;
    try_lock_options.regular_frontier = &checkpoint_regular_frontier_;
  } else {
    try_lock_options.copy_holder_wait_deadline = std::min(
        CoarseMonoClock::Now() +
            MonoDelta::FromMilliseconds(FLAGS_local_catalog_noncopy_checkpoint_wait_ms),
        init_deadline_ == CoarseTimePoint::max() ? CoarseTimePoint::max()
                                                 : init_deadline_ - 500ms);
  }
  auto status = tablet->snapshots().CreateCheckpoint(checkpoint_dir_,
      tablet::CreateCheckpointIn::kSubDir,
      tablet::TabletSnapshots::UseTryLock::kTrue,
      tablet::TabletSnapshots::SkipVectorIndexFlush::kTrue,
      try_lock_options);
  if (for_local_catalog_copy_ && !status.ok()) {
    // TryAgain comes only from the read operation, which a pending restore pauses, so it is
    // refused rather than retried.
    switch (checkpoint_refusal) {
      case tablet::CopyCheckpointRefusal::kSnapshotWaiting:
        return RefuseCopy(status, LocalCatalogCopyRefusal::kSnapshotWaiting);
      case tablet::CopyCheckpointRefusal::kRestorePending:
        return RefuseCopy(status, LocalCatalogCopyRefusal::kRestorePending);
      case tablet::CopyCheckpointRefusal::kNone:
        break;
    }
    if (status.IsTryAgain() || status.IsInternalError() || status.IsIllegalState() ||
        status.IsShutdownInProgress()) {
      return RefuseCopy(status);
    }
    return status;
  }
  if (status.ok()) {
    auto max_retries = FLAGS_rbs_init_max_number_of_retries;
    // A copy session always re-reads the superblock, so that it holds every CHANGE_METADATA at or
    // below the checkpoint's frontiers.
    if (max_retries != 0 || for_local_catalog_copy_) {
      tablet::RaftGroupReplicaSuperBlockPB new_superblock;
      RETURN_NOT_OK(ReadSuperblockFromDisk(&new_superblock));
      if (AsString(tablet_superblock_) != AsString(new_superblock)) {
        auto msg = "Metadata changed while creating checkpoint";
        status = retry >= max_retries ? STATUS(IllegalState, msg) : STATUS(TryAgain, msg);
        LOG_WITH_PREFIX(INFO) << status;
        return for_local_catalog_copy_ && status.IsIllegalState() ? RefuseCopy(status) : status;
      }
      if (PREDICT_FALSE(FLAGS_TEST_rbs_fail_checkpoint) && retry + 1 < max_retries) {
        LOG_AND_RETURN(WARNING, STATUS_FORMAT(TryAgain, "FLAGS_TEST_rbs_fail_checkpoint set"));
      }
    }

    *kv_store->mutable_rocksdb_files() = VERIFY_RESULT(tablet::ListFiles(checkpoint_dir_));
  } else if (!status.IsNotSupported()) {
    RETURN_NOT_OK(status);
  }

  return last_logged_opid;
}

void RemoteBootstrapSession::RemoveCheckpointDir() {
  // Delete checkpoint directory.
  if (checkpoint_dir_.empty()) {
    LOG_WITH_PREFIX(INFO) << "No checkpoint directory was created for this session";
    return;
  }
  auto s = env()->DeleteRecursively(checkpoint_dir_);
  if (!s.ok()) {
    LOG_WITH_PREFIX(WARNING)
        << Format("Unable to delete checkpoint directory $0: $1", checkpoint_dir_, s);
    return;
  }
  LOG_WITH_PREFIX(INFO) << "Successfully deleted checkpoint directory " << checkpoint_dir_;
}

Status RemoteBootstrapSession::InitBootstrapSession(const InitBootstrapSessionOptions& options) {
  // Take locks to support re-initialization of the same session.
  std::lock_guard lock(mutex_);
  for_local_catalog_copy_ = options.for_local_catalog_copy;
  init_deadline_ = options.deadline;
  copy_refusal_ = LocalCatalogCopyRefusal::kNone;
  local_catalog_checkpoint_.reset();
  if (for_local_catalog_copy_) {
    RETURN_NOT_OK(CheckLocalCatalogCopyAllowed());
  }
  RETURN_NOT_OK(UnregisterAnchorIfNeededUnlocked());

  // Earliest WAL op index the source must retain -- the floor below which Log::GC() will not
  // delete. Compute it BEFORE registering our own log anchor, since GetEarliestRegisteredLogIndex()
  // inside GetEarliestNeededLogIndex() would otherwise pin the result to whatever we register at.
  //
  // GetEarliestNeededLogIndex() returns two floors: earliest_needed_log_index (what the tablet
  // itself needs) and log_index_needed_by_cdc (what the CDCSDK/xCluster (xrepl) retention barrier
  // needs). Log::GC() keeps segments at/above the xrepl barrier even when they sit below the
  // earliest-needed index. RBS must honor it too: once the destination is promoted to leader it
  // becomes the xrepl source and serves GetChanges by reading the WAL (not the RocksDB SSTs).
  // Shipping only segments at/above the earliest-needed index would drop ones below it that are
  // still at/above the xrepl barrier -- the WAL the new leader needs -- and GetChanges would then
  // fail with "logs ... have been garbage collected". So lower the floor to the same boundary GC
  // uses.
  // When no xrepl consumer constrains retention, log_index_needed_by_cdc is int64 max, so the min
  // is a no-op and RBS behaves exactly as before for non-xrepl tablets.
  const auto min_retain_log_index_info = VERIFY_RESULT(tablet_peer_->GetEarliestNeededLogIndex());
  const int64_t rbs_min_op_idx = std::min(
      min_retain_log_index_info.earliest_needed_log_index,
      min_retain_log_index_info.log_index_needed_by_cdc);

  // Prevent log GC from going below rbs_min_op_idx while we grab log segments and tablet
  // metadata. Pre-fix this code path did Register(MinimumOpId().index() = 0) here and later
  // UpdateRegistration'd to the first kept segment's min_replicate_index; because the pre-fix
  // path also kept every on-disk segment, that subsequent bump landed at the oldest on-disk
  // segment's minimum, effectively pinning GC at the bottom of the log for the duration of the
  // session. On a slow or repeatedly-retried RBS the same source would then accumulate more and
  // more redundant segments behind that anchor, forming a vicious cycle in which each new RBS
  // attempt had to ship strictly more data than the last. Registering at rbs_min_op_idx (the
  // earliest op index any consumer still needs) breaks that cycle: GC can continue reclaiming
  // everything strictly below this floor while the session is alive.
  string anchor_owner_token = Format("RemoteBootstrap-$0", session_id_);
  tablet_peer_->log_anchor_registry()->Register(
      rbs_min_op_idx, anchor_owner_token, &log_anchor_);

  // The log anchor keeps the tablet from replacing segments with a newer marker, which the
  // checkpoint below might not cover. TabletPeer::EnterQuiescentMode checks anchors after it
  // publishes the marker.
  quiescent_marker_ = tablet_peer_->log()->quiescent_marker();

  if (for_local_catalog_copy_) {
    RETURN_NOT_OK(PreFlushForLocalCatalogCopy());
    TEST_PAUSE_IF_FLAG_WITH_LOG_PREFIX(TEST_local_catalog_pause_after_preflush);
  }

  OpId last_logged_opid;
  for (int retry = 0;; ++retry) {
    auto res = CreateSnapshot(retry);
    if (res.ok()) {
      last_logged_opid = *res;
      break;
    }
    RemoveCheckpointDir();
    if (!res.status().IsTryAgain() || copy_refusal_ != LocalCatalogCopyRefusal::kNone) {
      return res.status();
    }
  }

  // A copy downloads neither WAL nor retryable requests, so it needs no remote log anchor and no
  // bootstrap state flush.
  if (for_local_catalog_copy_) {
    RETURN_NOT_OK(CompleteLocalCatalogCheckpoint());
  } else {
    // When the current peer is a follower and is serving rbs, make the leader anchor its log at
    // the last_logged_opid of the current peer. Since all data until that index will anyways be
    // served by this peer, we need not register the anchor at a preceeding index.
    remote_log_anchor_index_ = last_logged_opid.index;
    RETURN_NOT_OK(RegisterRemoteLogAnchorUnlocked());
  }

  std::optional<OpId> min_synced_op_id;
  // Copy the retryable requests if it exists.
  if (FLAGS_enable_flush_retryable_requests && !for_local_catalog_copy_) {
    Status s = tablet_peer_->FlushBootstrapState();
    if (s.ok() || s.IsAlreadyPresent()) {
      retryable_requests_filepath_ = JoinPathSegments(checkpoint_dir_, kRetryableRequestsFileName);
      auto copy_result = tablet_peer_->CopyBootstrapStateTo(*retryable_requests_filepath_);
      if (!copy_result.ok()) {
        LOG_WITH_PREFIX(WARNING) << "Copy retryable requests failed: " << s;
        retryable_requests_filepath_.reset();
      } else {
        min_synced_op_id = *copy_result;
      }
    } else {
      LOG_WITH_PREFIX(WARNING)
          << "Remote bootstrap session: flush retryable requests failed: " << s;
    }
  }

  RETURN_NOT_OK(InitSources());

  // It's possible that the wal segment is not synced and the retryable requests file
  // is newer than the data of wal file downloaded by remote peer. The remote peer will
  // reject newer ops that covered by retryable requests but not in the wal segment by
  // incorrectly detect them as duplicate.
  if (min_synced_op_id) {
    auto log_msg = Format("wait for OP($0) to be synced", *min_synced_op_id);
    LOG_WITH_PREFIX(INFO) << "Start to " << log_msg;
    auto wait_result = tablet_peer_->log()->WaitForSafeOpIdToApply(*min_synced_op_id);
    if (wait_result.empty()) {
      return STATUS_FORMAT(TimedOut, "Failed to $0", log_msg);
    }
  }

  // Get the current segments from the log, including the active segment. The Log doesn't add the
  // active segment to the log reader's list until a header has been written to it (but it will
  // not have a footer).
  RETURN_NOT_OK(tablet_peer_->log()->GetSegmentsSnapshot(&log_segments_));

  // Pin the whole snapshot before computing the trim below, then raise the anchor to the front of
  // the trimmed plan once it is known (see the UpdateRegistration further down).
  //
  // Why: the plan may keep segments that sit BELOW rbs_min_op_idx, kept by the time-based
  // retention mirrored in the trim scan. The anchor registered at the top of this function does
  // not reach those, and the time policy alone does not protect them either, because it expires:
  // a segment aging out of the window between the trim scan and the anchor update would become
  // GC-able exactly while it is part of our plan. That is not a survivable blip. The destination
  // walks segment sequence numbers upward from the front of the plan and treats the first
  // unresolvable one as end-of-log (RemoteBootstrapClient::DownloadWALs), so losing the FRONT of
  // the plan makes it stop immediately and download NOTHING -- including the segments at/above
  // rbs_min_op_idx that it actually needs -- without surfacing an error. (OpenLogSegment now
  // fails loudly rather than silently for that case; this pin is what keeps it from arising.)
  //
  // The pin holds only across the in-memory trim computation below (no I/O, so microseconds) and
  // is raised before this function returns -- it is NOT the bottom pin that used to make WAL pile
  // up behind a slow RBS (see the Register() comment above), which sat at index 0 and spanned
  // both the checkpoint phase and the whole data transfer.
  int64_t snapshot_pin_index = rbs_min_op_idx;
  for (const auto& segment : log_segments_) {
    if (segment->HasFooter() && segment->footer().has_min_replicate_index()) {
      snapshot_pin_index = std::min(snapshot_pin_index, segment->footer().min_replicate_index());
      break;
    }
  }
  RETURN_NOT_OK(tablet_peer_->log_anchor_registry()->UpdateRegistration(
      snapshot_pin_index, &log_anchor_));

  // Compute the contiguous prefix of segments that the destination does not need directly from
  // the local `log_segments_` snapshot, instead of re-querying Log::GetSegmentsToGC. Driving the
  // trim off the frozen snapshot we just took eliminates a race with the GC thread: between
  // GetSegmentsSnapshot and a second call back into Log, GC could physically reclaim a segment
  // below rbs_min_op_idx (allowed by our anchor, which only pins at rbs_min_op_idx and above).
  // The two calls would then disagree about which segments exist, num_to_skip would under-count,
  // log_segments_ would retain references to a segment whose file is gone, and the destination's
  // later FetchData would hit WAL_SEGMENT_NOT_FOUND -- the exact vicious-cycle symptom this fix
  // is meant to break. (With the pin above in place the snapshot is now also stable for the
  // duration of the computation, so the decision below cannot be invalidated as it is being made.)
  //
  // The predicate below mirrors what Log::GetSegmentsToGC would decide, evaluated on the frozen
  // snapshot (it only reads segment footers and Log's atomics, never the live segment state):
  //   - Index-based reachability: stop at the active footer-less segment; stop at the first
  //     segment that still contains entries at/above rbs_min_op_idx. rbs_min_op_idx already folds
  //     in the xrepl (CDCSDK/xCluster) retained index (computed above), so segments the
  //     destination will still need for change capture once it becomes leader are kept here.
  //   - Time-based retention: stop at the first segment still inside the wal_retention_secs()
  //     window (Log::SegmentAgedOutOfTimeRetention is the same per-segment predicate GC's
  //     ApplyTimeRetentionPolicy applies; close timestamps are non-decreasing across segments, so
  //     the first in-window segment ends the skippable prefix). The window is an operator-visible
  //     retention guarantee, not a durability requirement: it is what lets a temporarily-down
  //     peer catch up from a future leader via the WAL instead of a full remote bootstrap
  //     (FLAGS_log_min_seconds_to_retain), and it is the time-based safety margin CDCSDK/xCluster
  //     layer over the xrepl index barrier (FLAGS_cdc_wal_retention_time_secs). A re-bootstrapped
  //     replica must come back holding that window, or the tablet's effective retention silently
  //     drops to the weakest replica's WAL tail after a leader change. See GH #32740.
  //   - FLAGS_log_min_segments_to_retain, applied below together with the lazy-superblock-flush
  //     clamp.
  // Two GC-side details are deliberately NOT mirrored: the in-flight log-copy floor (it protects
  // a source-local Log::CopyTo; the destination never replays those ops), and the max-time /
  // min-disk-space overrides inside LogReader::GetSegmentPrefixNotIncluding (those only ever let
  // GC delete MORE under disk pressure, so omitting them only makes RBS ship more, never less).
  size_t num_to_skip = 0;
  for (const auto& segment : log_segments_) {
    if (!segment->HasFooter()) {
      break;
    }
    if (segment->footer().max_replicate_index() >= rbs_min_op_idx) {
      break;
    }
    if (!tablet_peer_->log()->SegmentAgedOutOfTimeRetention(*segment)) {
      break;
    }
    ++num_to_skip;
  }

  // Bound num_to_skip so the destination always receives a minimum number of trailing segments:
  //   - FLAGS_log_min_segments_to_retain mirrors GC's own min-segments clamp (the max_to_delete
  //     bound in Log::GetSegmentsToGCUnlocked), so a re-bootstrapped replica comes back with at
  //     least as many trailing segments as the source's GC is required to leave behind.
  //   - When lazy superblock flush is enabled on this tablet (currently colocated tables only),
  //     local bootstrap on the destination needs to replay at least
  //     kMinSegmentsToReplayWithLazySuperblockFlush trailing WAL segments to pick up
  //     committed-but-unflushed CHANGE_METADATA_OPs. GetEarliestNeededLogIndex already accounts
  //     for the actual MinUnflushedChangeMetadataOpId, but bound num_to_skip defensively. See the
  //     long comment around kMinSegmentsToReplayWithLazySuperblockFlush in tablet_bootstrap.cc.
  // The final min() against the snapshot size handles the case where the source itself has fewer
  // segments than the floor -- e.g. the brief window during a segment rollover where the new
  // active segment has been allocated and given a footer-less old active, but the new active has
  // not yet been registered with LogReader via AppendEmptySegment -- by shipping everything we
  // have rather than letting the snapshot scan trim further.
  size_t min_segments_to_keep =
      static_cast<size_t>(std::max(FLAGS_log_min_segments_to_retain, 0));
  if (tablet_peer_->tablet_metadata()->IsLazySuperblockFlushEnabled()) {
    min_segments_to_keep = std::max(
        min_segments_to_keep, tablet::kMinSegmentsToReplayWithLazySuperblockFlush);
  }
  min_segments_to_keep = std::min(min_segments_to_keep, log_segments_.size());
  num_to_skip = std::min(num_to_skip, log_segments_.size() - min_segments_to_keep);

  // The destination's Log::Init deletes segments that the marker covers. They may also be deleted
  // here right now, if TabletPeer::EnterQuiescentMode checked anchors before we registered ours.
  if (quiescent_marker_) {
    size_t num_covered = 0;
    for (const auto& segment : log_segments_) {
      if (!log::Log::SegmentCoveredByQuiescentMarker(*segment, *quiescent_marker_)) {
        break;
      }
      ++num_covered;
    }
    num_to_skip = std::max(num_to_skip, num_covered);
  }

  LOG_WITH_PREFIX(INFO)
      << "Computed WAL segments to ship: keeping=" << log_segments_.size() - num_to_skip
      << " (skipping " << num_to_skip << " of " << log_segments_.size()
      << " on-disk segments below retained op index " << rbs_min_op_idx
      << ", wal_retention_secs=" << tablet_peer_->log()->wal_retention_secs()
      << ", min_segments_to_keep=" << min_segments_to_keep
      << ", lazy_sb_flush="
      << tablet_peer_->tablet_metadata()->IsLazySuperblockFlushEnabled()
      << ", quiescent_marker_index="
      << (quiescent_marker_ ? quiescent_marker_->op_id().index() : -1)
      << ", last_logged_opid=" << last_logged_opid << ")";

  while (!log_segments_.empty() && num_to_skip) {
    RETURN_NOT_OK(log_segments_.pop_front());
    num_to_skip--;
  }

  if (!log_segments_.empty()) {
    const auto& snapshot_tail_segment = VERIFY_RESULT(log_segments_.back()).get();
    snapshot_max_wal_segment_seqno_ = snapshot_tail_segment->header().sequence_number();
  }

  // Holds the session open between the trim decision and the anchor update below, so a test can
  // age segments out of the retention window and run a GC pass against the pinned snapshot.
  TEST_PAUSE_IF_FLAG_WITH_LOG_PREFIX(TEST_rbs_pause_after_wal_trim);

  // log_anchor_index_ becomes the front of the trimmed plan. With time-based retention mirrored
  // above, that front can sit BELOW rbs_min_op_idx (in-window segments), where the anchor
  // registered at the top of this function does not reach; the snapshot pin taken before the trim
  // scan is what has protected them until this point. The UpdateRegistration below moves the
  // anchor UP from that pin to the front of the plan: the segments we decided to skip become
  // GC-able again immediately, while the ones we are about to ship stay pinned for the rest of
  // the session and cannot age out from under the destination mid-transfer.
  //
  // Note that an anchor pins by op index, so a plan front that has a footer but no
  // min_replicate_index (a closed segment holding no REPLICATE entries) would leave
  // log_anchor_index_ at last_logged_opid.index and the segment itself unpinned for the whole
  // transfer. That is not believed to be reachable -- segments roll on size, so a closed segment
  // has entries -- and OpenLogSegment fails loudly rather than silently if it ever happens.
  log_anchor_index_ = last_logged_opid.index;
  for (const auto& log_segment : log_segments_) {
    if (log_segment->HasFooter() && log_segment->footer().has_min_replicate_index()) {
      log_anchor_index_ = log_segment->footer().min_replicate_index();
      break;
    }
  }

  // Re-anchor on the highest OpId that was in the log right before we
  // snapshotted the log segments. This helps ensure that we don't end up in a
  // remote bootstrap loop due to a follower falling too far behind the
  // leader's log when remote bootstrap is slow. The remote controls when
  // this anchor is released by ending the remote bootstrap session.
  RETURN_NOT_OK(tablet_peer_->log_anchor_registry()->UpdateRegistration(
      log_anchor_index_, &log_anchor_));

  // Look up the committed consensus state.
  // We do this after snapshotting the log for YB table types to avoid a scenario where the latest
  // entry in the log has a term higher than the term stored in the consensus metadata, which
  // will result in a CHECK failure on RaftConsensus init.
  RETURN_NOT_OK(SetInitialCommittedState());

  start_time_ = MonoTime::Now();

  return Status::OK();
}

const std::string& RemoteBootstrapSession::tablet_id() const {
  return tablet_peer_->tablet_id();
}

const std::string& RemoteBootstrapSession::requestor_uuid() const {
  return requestor_uuid_;
}

namespace {

// Determine the length of the data chunk to return to the client.
int64_t DetermineReadLength(int64_t bytes_remaining, int64_t requested_len) {
  // Determine the size of the chunks we want to read.
  // Choose "system max" as a multiple of typical HDD block size (4K) with 4K to
  // spare for other stuff in the message, like headers, other protobufs, etc.
  const int32_t kSpareBytes = 4096;
  const int32_t kDiskSectorSize = 4096;
  auto system_max_chunk_size =
      ((FLAGS_rpc_max_message_size - kSpareBytes) / kDiskSectorSize) * kDiskSectorSize;
  CHECK_GT(system_max_chunk_size, 0) << "rpc_max_message_size is too low to transfer data: "
                                     << FLAGS_rpc_max_message_size;

  // The min of the {requested, system} maxes is the effective max.
  int64_t maxlen = requested_len > 0 ? std::min<int64_t>(requested_len, system_max_chunk_size)
                                     : system_max_chunk_size;
  return std::min(bytes_remaining, maxlen);
}

// Calculate the size of the data to return given a maximum client message
// length, the file itself, and the offset into the file to be read from.
Result<int64_t> GetResponseDataSize(GetDataPieceInfo* info) {
  // If requested offset is off the end of the data, bail.
  if (info->offset >= info->data_size) {
    info->error_code = RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST;
    return STATUS_FORMAT(InvalidArgument,
                         "Requested offset ($0) is beyond the data size ($1)",
                         info->offset, info->data_size);
  }

  auto result = DetermineReadLength(info->bytes_remaining(), info->client_maxlen);
  DCHECK_GT(result, 0);
  if (info->client_maxlen > 0) {
    DCHECK_LE(result, info->client_maxlen);
  }

  return result;
}

// Read a chunk of a file into a buffer.
// data_name provides a string for the block/log to be used in error messages.
Status ReadFileChunkToBuf(RandomAccessFile* file, const string& data_name, GetDataPieceInfo* info) {
  auto response_data_size = VERIFY_RESULT_PREPEND(
      GetResponseDataSize(info), Format("Error reading $0", data_name));

  Stopwatch chunk_timer(Stopwatch::THIS_THREAD);
  chunk_timer.start();

  // Writing into a std::string buffer is basically guaranteed to work on C++11,
  // however any modern compiler should be compatible with it.
  // Violates the API contract, but avoids excessive copies.
  info->data.resize(response_data_size);
  auto buf = reinterpret_cast<uint8_t*>(const_cast<char*>(info->data.data()));
  Slice slice;
  Status s = env_util::ReadFully(file, info->offset, response_data_size, &slice, buf);
  if (PREDICT_FALSE(!s.ok())) {
    s = s.CloneAndPrepend(Format("Unable to read existing file for $0", data_name));
    LOG(WARNING) << s;
    info->error_code = RemoteBootstrapErrorPB::IO_ERROR;
    return s;
  }
  // Figure out if Slice points to buf or if Slice points to the mmap.
  // If it points to the mmap then copy into buf.
  if (slice.data() != buf) {
    memcpy(buf, slice.data(), slice.size());
  }
  chunk_timer.stop();
  TRACE("Remote bootstrap: $0: $1 total bytes read. Total time elapsed: $2",
        data_name, response_data_size, chunk_timer.elapsed().ToString());

  return Status::OK();
}

} // namespace

Env* RemoteBootstrapSession::env() const {
  return tablet_peer_->tablet_metadata()->fs_manager()->env();
}

RemoteBootstrapSource* RemoteBootstrapSession::Source(DataIdPB::IdType id_type) const {
  size_t idx = id_type;
  return idx < sources_.size() ? sources_[idx].get() : nullptr;
}

Status RemoteBootstrapSession::ValidateDataId(const yb::tserver::DataIdPB& data_id) {
  const auto& source = Source(data_id.type());

  if (source) {
    return source->ValidateDataId(data_id);
  }

  switch (data_id.type()) {
    case DataIdPB::LOG_SEGMENT:
      if (PREDICT_FALSE(!data_id.wal_segment_seqno())) {
        return STATUS(InvalidArgument,
            "segment sequence number must be specified for type == LOG_SEGMENT",
            data_id.ShortDebugString());
      }
      return Status::OK();
    case DataIdPB::ROCKSDB_FILE:
      if (PREDICT_FALSE(data_id.file_name().empty())) {
        return STATUS(InvalidArgument,
            "file name must be specified for type == ROCKSDB_FILE",
            data_id.ShortDebugString());
      }
      return Status::OK();
    case DataIdPB::RETRYABLE_REQUESTS:
      return Status::OK();
    case DataIdPB::SNAPSHOT_FILE: FALLTHROUGH_INTENDED;
    case DataIdPB::UNKNOWN:
      return STATUS(InvalidArgument, "Type not supported", data_id.ShortDebugString());
  }
  LOG_WITH_PREFIX(FATAL) << "Invalid data id type: " << data_id.type();
}

Status RemoteBootstrapSession::GetDataPiece(const DataIdPB& data_id, GetDataPieceInfo* info) {
  SCOPED_WAIT_STATUS(RemoteBootstrap_ReadDataFromFile);
  const auto& source = sources_[data_id.type()];

  if (source) {
    // Fetching a snapshot file chunk.
    RETURN_NOT_OK_PREPEND(
        source->GetDataPiece(data_id, info),
        "Unable to get piece of snapshot file");
    return Status::OK();
  }


  switch (data_id.type()) {
    case DataIdPB::LOG_SEGMENT: {
      // Fetching a log segment chunk.
      RETURN_NOT_OK_PREPEND(GetLogSegmentPiece(data_id.wal_segment_seqno(), info),
                            "Unable to get piece of log segment");
      break;
    }
    case DataIdPB::ROCKSDB_FILE: {
      // Fetching a RocksDB file chunk.
      const string file_name = data_id.file_name();
      RETURN_NOT_OK_PREPEND(GetRocksDBFilePiece(data_id.file_name(), info),
                            "Unable to get piece of RocksDB file");
      break;
    }
    case DataIdPB::RETRYABLE_REQUESTS: {
      // Fetching the retryable requests file (may be abscent).
      RETURN_NOT_OK_PREPEND(GetRetryableRequestsFilePiece(info),
                            "Unable to get piece of retryable requests file");
      break;
    }
    default:
      info->error_code = RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST;
      return STATUS_FORMAT(InvalidArgument, "Invalid request type $0", data_id.type());
  }
  DCHECK(info->client_maxlen == 0 ||
         info->data.size() <= implicit_cast<size_t>(info->client_maxlen))
      << "client_maxlen: " << info->client_maxlen << ", data->size(): " << info->data.size();

  return Status::OK();
}

Status RemoteBootstrapSession::GetLogSegmentPiece(uint64_t segment_seqno, GetDataPieceInfo* info) {
  std::shared_ptr<RandomAccessFile> file;
  {
    std::lock_guard lock(mutex_);
    if (opened_log_segment_seqno_ != segment_seqno) {
      RETURN_NOT_OK(OpenLogSegment(segment_seqno, &info->error_code));
    }
    info->data_size = opened_log_segment_file_size_;
    file = opened_log_segment_file_;
  }
  RETURN_NOT_OK(ReadFileChunkToBuf(file.get(), Format("log segment $0", segment_seqno), info));

  // Note: We do not eagerly close log segment files, since we share ownership
  // of the LogSegment objects with the Log itself.

  return Status::OK();
}

Status RemoteBootstrapSession::GetRocksDBFilePiece(
    const std::string& file_name, GetDataPieceInfo* info) {
  return GetFilePiece(checkpoint_dir_, file_name, env(), info);
}

Status RemoteBootstrapSession::GetRetryableRequestsFilePiece(GetDataPieceInfo* info) {
  if (!retryable_requests_filepath_.has_value()) {
    return Status::OK();
  }
  return GetFilePiece(checkpoint_dir_, kRetryableRequestsFileName, env(), info);
}

Status RemoteBootstrapSession::GetFilePiece(
    const std::string& path, const std::string& file_name, Env* env, GetDataPieceInfo* info) {
  auto file_path = JoinPathSegments(path, file_name);
  if (!env->FileExists(file_path)) {
    info->error_code = RemoteBootstrapErrorPB::ROCKSDB_FILE_NOT_FOUND;
    return STATUS(NotFound, Format("Unable to find RocksDB file $0 in directory $1",
                                   file_name, path));
  }

  std::unique_ptr<RandomAccessFile> readable_file;

  RETURN_NOT_OK(env->NewRandomAccessFile(file_path, &readable_file));

  info->data_size = VERIFY_RESULT(readable_file->Size());
  auto inode = VERIFY_RESULT(readable_file->INode());
  VLOG(2) << "Reading RocksDB file. File path: " << file_path << ", file size: " << info->data_size
          << ", inode: " << inode;

  RETURN_NOT_OK(ReadFileChunkToBuf(
      readable_file.get(), Format("rocksdb file $0", file_name), info));

  return Status::OK();
}

// Add a file to the cache and populate the given ImmutableRandomAcccessFileInfo
// object with the file ref and size.
template <class Collection, class Key, class Readable>
static Status AddImmutableFileToMap(Collection* const cache,
                                    const Key& key,
                                    const Readable& readable,
                                    uint64_t size) {
  // Sanity check for 0-length files.
  if (size == 0) {
    return STATUS(Corruption, "Found 0-length object");
  }

  // Looks good, add it to the cache.
  typedef typename Collection::mapped_type InfoPtr;
  typedef typename InfoPtr::element_type Info;
  CHECK(cache->emplace(key, std::make_unique<Info>(readable, size)).second);

  return Status::OK();
}

Status RemoteBootstrapSession::ReadSuperblockFromDisk(tablet::RaftGroupReplicaSuperBlockPB* out) {
  const string& tablet_id = tablet_peer_->tablet_id();

  // Read the SuperBlock from disk.
  const RaftGroupMetadataPtr& metadata = tablet_peer_->tablet_metadata();
  RETURN_NOT_OK(metadata->Flush(tablet::OnlyIfDirty::kTrue));
  RETURN_NOT_OK_PREPEND(
      metadata->ReadSuperBlockFromDisk(out ? out : &tablet_superblock_),
      Format("Unable to access superblock for tablet $0", tablet_id));

  return Status::OK();
}

Result<tablet::TabletPtr> RemoteBootstrapSession::GetRunningTablet() {
  auto tablet = tablet_peer_->shared_tablet_maybe_null();
  if (PREDICT_FALSE(!tablet)) {
    return STATUS(IllegalState, "Tablet is not running");
  }
  return tablet;
}

Status RemoteBootstrapSession::InitSources() {
  for (const auto& source : sources_) {
    if (source) {
      RETURN_NOT_OK(source->Init());
    }
  }
  return Status::OK();
}

Status RemoteBootstrapSession::OpenLogSegment(
    uint64_t segment_seqno, RemoteBootstrapErrorPB::Code* error_code) {
  // Note(#29963): If we ever fix the slow intent apply problem with increasing num sst files
  // or enable compaction during tablet bootstrap, we can go back to shipping incremental WALs.
  if (PREDICT_TRUE(FLAGS_rbs_skip_stream_incremental_wal) &&
      segment_seqno > snapshot_max_wal_segment_seqno_) {
    *error_code = RemoteBootstrapErrorPB::WAL_SEGMENT_NOT_FOUND;
    return STATUS_FORMAT(
        NotFound,
        "WAL segment $0 is past snapshot boundary ($1) for this remote bootstrap session",
        segment_seqno, snapshot_max_wal_segment_seqno_);
  }
  auto active_seqno = tablet_peer_->log()->active_segment_sequence_number();
  auto log_segment_result = tablet_peer_->log()->GetSegmentBySequenceNumber(segment_seqno);
  // Usually active log segment is extended, while sent of the wire. So we cannot send next segment,
  // Otherwise entries at end of previously active log segment could be missing.
  if (opened_log_segment_active_ && segment_seqno != opened_log_segment_seqno_) {
    *error_code = RemoteBootstrapErrorPB::WAL_SEGMENT_NOT_FOUND;
    return STATUS_FORMAT(NotFound, "Already sent active log segment, don't send $0", segment_seqno);
  }
  if (!log_segment_result.ok()) {
    *error_code = RemoteBootstrapErrorPB::WAL_SEGMENT_NOT_FOUND;
    // Distinguish "fell off the bottom of the log" from "walked past the end of the log".
    //
    // The destination requests segments by sequence number starting at the front of the plan and
    // walking upward, and uses NotFound as its end-of-log terminator: on NotFound it stops
    // downloading and reports success (RemoteBootstrapClient::DownloadWALs). That is correct for a
    // seqno above the active segment, but if a segment BELOW the active one is unresolvable it was
    // GC'd out from under this session, and answering NotFound would make the destination silently
    // truncate its WAL download there -- when the hole is at the front of the plan, it would come
    // back having downloaded no WAL at all. Segment sequence numbers are contiguous and GC only
    // ever reclaims a prefix, so seqno < active_seqno is exactly that case. Fail with a different
    // status so the destination aborts the download and retries the bootstrap with a fresh
    // session, which recomputes the plan against what actually survives.
    //
    // The status type is what the destination keys off (it is reconstructed from the status PB by
    // ExtractRemoteError); the error code stays WAL_SEGMENT_NOT_FOUND, so no protocol change and
    // no dependency on the destination being upgraded.
    if (segment_seqno < active_seqno) {
      return STATUS_FORMAT(
          IllegalState,
          "Log segment $0 was garbage collected on the source mid-session (active segment is "
          "$1): $2",
          segment_seqno, active_seqno, log_segment_result.status());
    }
    return STATUS_FORMAT(
        NotFound, "Log segment $0 not found: $1", segment_seqno, log_segment_result.status());
  }
  const log::ReadableLogSegmentPtr log_segment = *log_segment_result;
  opened_log_segment_file_size_ =
      log_segment->get_encryption_header_size() + log_segment->readable_to_offset();
  opened_log_segment_seqno_ = segment_seqno;
  opened_log_segment_file_ = log_segment->readable_file_checkpoint();
  opened_log_segment_active_ = active_seqno == segment_seqno;

  if (log_segment->HasFooter() &&
      log_segment->footer().min_replicate_index() > log_anchor_index_) {
    log_anchor_index_ = log_segment->footer().min_replicate_index();

    // Update log anchor, since we don't need older logs anymore.
    auto status = tablet_peer_->log_anchor_registry()->UpdateRegistration(
        log_anchor_index_, &log_anchor_);
    if (!status.ok()) {
      *error_code = RemoteBootstrapErrorPB::UNKNOWN_ERROR;
      return status;
    }
    // Update remote log anchor on the leader when the current peer serving rbs is a follower.
    if (log_anchor_index_ > remote_log_anchor_index_) {
      remote_log_anchor_index_ = log_anchor_index_;
      RETURN_NOT_OK(UpdateRemoteLogAnchorUnlocked());
    }
  }

  return Status::OK();
}

Status RemoteBootstrapSession::UnregisterAnchorIfNeededUnlocked() {
  return tablet_peer_->log_anchor_registry()->UnregisterIfAnchored(&log_anchor_);
}

void RemoteBootstrapSession::SetSuccess() {
  std::lock_guard lock(mutex_);
  succeeded_.store(true);
  // Can early clear the checkpoints dir since the session already succeeded (data sent to client),
  // and we don't need the snapshot anymore. In case of failure, the session is removed right away
  // which would anyways clear the checkpoints dir.
  RemoveCheckpointDir();
}

void RemoteBootstrapSession::EnsureRateLimiterIsInitialized() {
  if (!rate_limiter_.IsInitialized()) {
    InitRateLimiter();
  }
}

Status RemoteBootstrapSession::RefreshRemoteLogAnchorSessionAsync() {
  if (rbs_anchor_client_ && rbs_anchor_session_created_) {
    RETURN_NOT_OK(rbs_anchor_client_->KeepLogAnchorAliveAsync(Succeeded()));
  }
  return Status::OK();
}

void RemoteBootstrapSession::InitRateLimiter() {
  if (FLAGS_remote_bootstrap_rate_limit_bytes_per_sec > 0 && nsessions_) {
    // Calling SetTargetRateUpdater will activate the rate limiter.
    rate_limiter_.SetTargetRateUpdater([this]() -> uint64_t {
      DCHECK_GT(FLAGS_remote_bootstrap_rate_limit_bytes_per_sec, 0);
      if (FLAGS_remote_bootstrap_rate_limit_bytes_per_sec <= 0) {
        YB_LOG_EVERY_N(WARNING, 1000)
            << "Invalid value for remote_bootstrap_rate_limit_bytes_per_sec: "
            << FLAGS_remote_bootstrap_rate_limit_bytes_per_sec;
        // Since the rate limiter is initialized, it's expected that the value of
        // FLAGS_remote_bootstrap_rate_limit_bytes_per_sec is greater than 0. Since this is not the
        // case, we'll log an error, and set the rate to 50 MB/s.
        return 50_MB;
      }
      auto nsessions = nsessions_->load(std::memory_order_acquire);
      if (nsessions > 0) {
        return FLAGS_remote_bootstrap_rate_limit_bytes_per_sec / nsessions;
      } else {
        LOG_WITH_PREFIX(DFATAL) << "Invalid number of sessions: " << nsessions;
        return FLAGS_remote_bootstrap_rate_limit_bytes_per_sec;
      }
    });
  }
  rate_limiter_.Init();
}

Status RemoteBootstrapSession::RegisterRemoteLogAnchorUnlocked() {
  if (rbs_anchor_client_) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "index=" << remote_log_anchor_index_;
    RETURN_NOT_OK(rbs_anchor_client_->RegisterLogAnchor(
        tablet_peer_->tablet_id(), remote_log_anchor_index_, Succeeded()));
    rbs_anchor_session_created_ = true;
  }
  return Status::OK();
}

Status RemoteBootstrapSession::UpdateRemoteLogAnchorUnlocked() {
  if (rbs_anchor_client_) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "index=" << remote_log_anchor_index_;
    RETURN_NOT_OK(rbs_anchor_client_->UpdateLogAnchorAsync(remote_log_anchor_index_, Succeeded()));
  }
  return Status::OK();
}

Status RemoteBootstrapSession::UnregisterRemotelogAnchor() {
  if (rbs_anchor_client_) {
    VLOG_WITH_PREFIX_AND_FUNC(4);
    RETURN_NOT_OK(rbs_anchor_client_->UnregisterLogAnchor());
  }
  return Status::OK();
}

} // namespace tserver
} // namespace yb
