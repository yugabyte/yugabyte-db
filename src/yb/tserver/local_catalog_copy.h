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
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"

#include "yb/gutil/ref_counted.h"
#include "yb/gutil/thread_annotations.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/tserver/local_catalog.pb.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/mem_tracker_fwd.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/result.h"
#include "yb/util/status.h"

namespace yb {

class Thread;
class ThreadPool;
class ThreadPoolToken;

namespace cdc {
class CDCRecordPB;
}  // namespace cdc

namespace tserver {

class MasterLeaderFinder;

YB_DEFINE_ENUM(LocalCatalogCopyState,
    // Not started yet.
    (kAbsent)
    // Copying the master leader's system catalog tablet and opening the copy.
    (kBootstrapping)
    // Open; pushes apply their records into the local copy tablet.
    (kOpen)
    (kStopped));

YB_DEFINE_ENUM(LocalCatalogGateResult,
    // The release may publish its catalog versions and unlock.
    (kPass)
    // The copy did not reach the release's safe time in time; the release keeps its locks.
    (kBehind));

// A tserver's copy of the master's system catalog tablet. Its thread copies the tablet from the
// master leader by remote bootstrap, opens it as a single-peer group of the tserver's own tablet
// manager, outside the tablets the tserver reports, and elects it leader.
class LocalCatalogCopy {
 public:
  LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager);
  ~LocalCatalogCopy();

  // Called once, right after construction.
  Status Init();

  // Starts the copy's thread. Needs the messenger.
  Status Start();

  // Stops new work: pushes answer ServiceUnavailable from now on, and the copy's tablet starts
  // shutting down. Needs the messenger to be running.
  void StartShutdown();

  // Joins the copy's thread and completes the shutdown of its tablet. Called after the messenger
  // is shut down.
  void CompleteShutdown();

  // Answers a push from the master leader. Returns ServiceUnavailable once stopped. Batches are
  // applied one at a time, in arrival order, on the copy's applier. A push equal to one still
  // queued waits for that one. A batch not applied in time to answer by the deadline stays
  // queued, and the answer is GAP at the copy's position.
  Status HandlePush(
      const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp,
      CoarseTimePoint deadline);

  // The gate of an object lock release on this copy. Queues the release's pages, a serialized
  // LocalCatalogChangesPB, on the applier and waits up to local_catalog_release_apply_wait_ms, and
  // no later than the deadline, for the copy's safe time to reach min_safe_time. Pages are not
  // queued when pages queued from the same position reach at least as far; pages that reach
  // further replace them. A copy that is not open passes.
  LocalCatalogGateResult GateRelease(
      HybridTime min_safe_time, const std::string& pages, CoarseTimePoint deadline);

  // The position and safe time of the copy while it is open.
  std::optional<std::pair<OpId, HybridTime>> OpenPosition() const;

  LocalCatalogCopyState state() const;

  // The master op id the copy holds every change up to: the last committed op id of the copied
  // log. Unset until the copy is opened.
  OpId applied_op_id() const;

  // The highest safe time the master has certified that the copy has fully applied.
  HybridTime safe_time() const;

  // The copy's tablet peer, once opened.
  tablet::TabletPeerPtr TEST_tablet_peer() const;

  // The number of pages and their serialized bytes, as received, for each release whose pages were
  // queued on the applier
  // while TEST_local_catalog_record_queued_release_pages was set.
  std::vector<std::pair<int, size_t>> TEST_queued_release_pages() const;

  // Reads every row of the table at the copy's safe time, each as name=value pairs. Returns the
  // rows and the read time.
  Result<std::pair<std::vector<std::string>, HybridTime>> TEST_ReadCopyRows(
      const std::string& table_id) const;

 private:
  struct Metrics;
  struct ApplyWait;
  struct PushTask;
  // A push's from_op_id, to_op_id and safe time.
  using PushKey = std::tuple<OpId, OpId, uint64_t>;
  struct ReleasePayload;

  struct QueuedReleasePages {
    uint64_t id;
    OpId from;
    OpId to;
    HybridTime safe_time;
    // Replaced by pages from the same position that reach further; skipped when they run.
    bool superseded = false;
    // Freed once superseded; taken by the applier when it runs.
    std::unique_ptr<ReleasePayload> payload;
  };

  void ThreadMain();

  // Copies the master leader's system catalog tablet and opens the copy, once. OK when the copy is
  // open.
  Status BootstrapAndOpen();
  Status DoBootstrapAndOpen(tablet::TabletPeerPtr* peer);
  Status WaitForInitDbDone();
  Result<HostPort> FindMasterLeader(MonoDelta timeout);
  Result<std::string> GetPeerUuid(const HostPort& host_port);

  void SetState(LocalCatalogCopyState state);
  bool Stopping() const { return stop_.load(std::memory_order_acquire); }
  // Waits up to `delay`, or until the copy is stopped. Returns false when stopped.
  bool WaitUnlessStopped(MonoDelta delay);
  // Waits while `flag` is set, unless the copy is stopped.
  void PauseWhile(const bool& flag, const char* name);

  // Runs task on the applier. With a wait, answers it with the task's status, or with
  // ServiceUnavailable when the task is dropped at shutdown without running.
  Status SubmitToApplier(std::function<Status()> task, std::shared_ptr<ApplyWait> wait);
  // Applies one batch at the copy's position. Runs on the applier.
  Status ApplyPushOnApplier(
      const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp);
  // Fills the answer with the copy's position and safe time.
  void FillAnswer(PushCatalogChangesResponsePB::Code code, PushCatalogChangesResponsePB* resp)
      REQUIRES(mutex_);
  void SetSafeTime(HybridTime safe_time) REQUIRES(mutex_);
  // Wakes the waits on the copy's state and safe time.
  void NotifyAll();

  Status ApplyBatch(const PushCatalogChangesRequestPB& req, const tablet::TabletPeerPtr& peer);
  Status ApplyRecords(
      const google::protobuf::RepeatedPtrField<cdc::CDCRecordPB>& records,
      const tablet::TabletPeerPtr& peer);
  Status WriteBatchToLocalTablet(
      const std::shared_ptr<WriteRequestMsg>& write_request, const tablet::TabletPeerPtr& peer);
  Status ApplyChangeMetadataRecord(
      const cdc::CDCRecordPB& record, const tablet::TabletPeerPtr& peer);

  std::string LogPrefix() const;

  TabletServer* const server_;
  TSTabletManager* const tablet_manager_;
  std::unique_ptr<Metrics> metrics_;
  // Created by Start.
  std::unique_ptr<MasterLeaderFinder> finder_;

  // One thread, one serial token: pushes and the pages of releases are applied one at a time.
  std::unique_ptr<ThreadPool> apply_pool_;
  std::unique_ptr<ThreadPoolToken> apply_token_;
  std::atomic<bool> apply_token_shut_down_{false};
  // Charged with the pushes and the pages of releases while they are queued on the applier.
  const MemTrackerPtr queued_changes_mem_tracker_;

  mutable std::mutex mutex_;
  std::condition_variable stop_cv_;
  // Notified when the safe time or the state changes.
  std::condition_variable safe_time_cv_;
  LocalCatalogCopyState state_ GUARDED_BY(mutex_) = LocalCatalogCopyState::kAbsent;
  tablet::TabletPeerPtr peer_ GUARDED_BY(mutex_);
  OpId applied_op_id_ GUARDED_BY(mutex_);
  HybridTime safe_time_ GUARDED_BY(mutex_) = HybridTime::kInvalid;
  std::map<PushKey, std::shared_ptr<PushTask>> queued_pushes_ GUARDED_BY(mutex_);
  std::vector<QueuedReleasePages> queued_release_pages_ GUARDED_BY(mutex_);
  uint64_t next_release_pages_id_ GUARDED_BY(mutex_) = 0;
  std::vector<std::pair<int, size_t>> TEST_queued_release_pages_ GUARDED_BY(mutex_);
  bool reseed_ GUARDED_BY(mutex_) = false;
  // Highest leader_term seen in any push. Stale reseeds from former leaders are rejected.
  int64_t newest_seen_leader_term_ GUARDED_BY(mutex_) = 0;
  // The peer whose shutdown StartShutdown started.
  tablet::TabletPeerPtr shutting_down_peer_ GUARDED_BY(mutex_);
  std::atomic<bool> stop_{false};

  scoped_refptr<Thread> thread_;
};

}  // namespace tserver
}  // namespace yb
