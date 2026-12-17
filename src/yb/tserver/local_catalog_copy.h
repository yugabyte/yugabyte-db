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
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"

#include "yb/gutil/ref_counted.h"
#include "yb/gutil/thread_annotations.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/tserver/local_catalog.pb.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/status.h"
#include "yb/util/status_callback.h"

namespace yb {

class Thread;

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

// A tserver's copy of the master's system catalog tablet. Its thread copies the tablet from the
// master leader by remote bootstrap, opens it as a single-peer group of the tserver's own tablet
// manager, outside the tablets the tserver reports, and elects it leader.
class LocalCatalogCopy {
 public:
  LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager);
  ~LocalCatalogCopy();

  // Starts the copy's thread. Needs the messenger.
  Status Start();

  // Stops new work: pushes answer ServiceUnavailable from now on, and the copy's tablet starts
  // shutting down. Needs the messenger to be running.
  void StartShutdown();

  // Joins the copy's thread and completes the shutdown of its tablet. Called after the messenger
  // is shut down.
  void CompleteShutdown();

  // Answers a push from the master leader. Returns ServiceUnavailable once stopped.
  Status HandlePush(const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp);

  LocalCatalogCopyState state() const;

  // The master op id the copy holds every change up to: the last committed op id of the copied
  // log. Unset until the copy is opened.
  OpId applied_op_id() const;

  // The highest safe time the master has certified that the copy has fully applied.
  HybridTime safe_time() const;

  // The time at which a new catalog snapshot reads the copy: its safe time. Invalid while the
  // copy cannot serve reads: not open, no safe time yet, or the tserver's YSQL lease is not live.
  HybridTime ReadableSafeTime() const;

  // Runs the request's reads on the copy at read_time and adds their responses to resp. Returns
  // false, with resp not changed, when the copy cannot serve them.
  Result<bool> TryRead(
      HybridTime read_time, CoarseTimePoint deadline, const PgPerformRequestMsg& req,
      rpc::Sidecars& sidecars, PgPerformResponseMsg* resp);

  // Calls `callback` once: with OK when the copy holds every catalog change committed at or before
  // `time`, with TimedOut at the deadline, or with ShutdownInProgress. Returns without waiting.
  // The callback must not block. It runs on one of: the caller's thread, before this returns,
  // when the copy already holds `time`; the thread that handles the master's push; the
  // messenger's timer thread, at the deadline; the thread that shuts the copy down. While a
  // caller waits, the copy asks the master leader to push the changes now. `time` is at most
  // this tserver's MaxGlobalNow().
  void WaitForSafeTime(HybridTime time, CoarseTimePoint deadline, StdStatusCallback callback);

  // Counts a catalog read request outside a DDL that went to the master.
  void NoteReadSentToMaster();

  // The copy's tablet peer, once opened.
  tablet::TabletPeerPtr TEST_tablet_peer() const;

 private:
  struct Metrics;

  bool CanServeReadsUnlocked() const REQUIRES(mutex_);

  void ThreadMain();

  // Copies the master leader's system catalog tablet and opens the copy, once. OK when the copy is
  // open.
  Status BootstrapAndOpen();
  Status DoBootstrapAndOpen(tablet::TabletPeerPtr* peer);
  Status WaitForInitDbDone();
  Result<HostPort> FindMasterLeader(MonoDelta timeout);
  Result<std::string> GetPeerUuid(const HostPort& host_port);

  struct SafeTimeWaiter {
    CoarseTimePoint deadline;
    StdStatusCallback callback;
  };
  using SafeTimeWaiters = std::multimap<HybridTime, SafeTimeWaiter>;

  // Removes the waiters whose time the copy has reached and returns their callbacks.
  std::vector<StdStatusCallback> TakeSatisfiedWaitersUnlocked() REQUIRES(mutex_);
  struct PushRequest {
    HybridTime floor;
    HostPort master_leader;
  };
  // If a push request is due now, marks one as in flight and returns it. The caller sends it with
  // SendPushRequest after it releases mutex_.
  std::optional<PushRequest> StartPushRequestUnlocked(CoarseTimePoint now) REQUIRES(mutex_);
  // Sends the push request without waiting for its answer. Called without mutex_.
  void SendPushRequest(const PushRequest& request);
  // `reached_leader` is false when the master at `leader` did not answer or is not the leader.
  void PushRequestDone(const HostPort& leader, bool reached_leader);
  // When the waiters' timer has to run next: at the earliest deadline of the waiters or when the
  // push request is repeated. Called after StartPushRequestUnlocked.
  CoarseTimePoint NextWaitersTimerTimeUnlocked(CoarseTimePoint next_deadline) REQUIRES(mutex_);
  // Has the waiters' timer run at `when`, unless it already runs at or before that time.
  void ScheduleWaitersTimerUnlocked(CoarseTimePoint when) REQUIRES(mutex_);
  // Ends the waiters past their deadline, repeats the push request when that is due, and runs
  // again while waiters remain.
  void WaitersTimer(rpc::ScheduledTaskId task, const Status& status);

  void SetState(LocalCatalogCopyState state);
  bool Stopping() const { return stop_.load(std::memory_order_acquire); }
  // Waits up to `delay`, or until the copy is stopped. Returns false when stopped.
  bool WaitUnlessStopped(MonoDelta delay);
  // Waits while `flag` is set, unless the copy is stopped.
  void PauseWhile(const bool& flag, const char* name);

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

  mutable std::mutex mutex_;
  std::condition_variable stop_cv_;
  LocalCatalogCopyState state_ GUARDED_BY(mutex_) = LocalCatalogCopyState::kAbsent;
  tablet::TabletPeerPtr peer_ GUARDED_BY(mutex_);
  OpId applied_op_id_ GUARDED_BY(mutex_);
  HybridTime safe_time_ GUARDED_BY(mutex_) = HybridTime::kInvalid;
  bool reseed_ GUARDED_BY(mutex_) = false;
  // Highest leader_term seen in any push. Stale reseeds from former leaders are rejected.
  int64_t newest_seen_leader_term_ GUARDED_BY(mutex_) = 0;
  // The open WaitForSafeTime calls by their time. One push request is in flight at a time, with
  // the highest of these times as its floor.
  SafeTimeWaiters safe_time_waiters_ GUARDED_BY(mutex_);
  // A waiter was added after the last push request was sent. Its time can be less than that
  // request's floor and still need a request: the master pushes at once with its current safe
  // time, which can be less than the waiter's time, and again when its clock reaches the floor.
  bool waiter_added_since_push_request_ GUARDED_BY(mutex_) = false;
  // When the push request is repeated if no waiter is added.
  CoarseTimePoint next_push_request_time_ GUARDED_BY(mutex_);
  bool push_request_in_flight_ GUARDED_BY(mutex_) = false;
  // The pending waiters' timer and the time it is set for.
  CoarseTimePoint waiters_timer_time_ GUARDED_BY(mutex_) = CoarseTimePoint::max();
  rpc::ScheduledTaskId waiters_timer_task_ GUARDED_BY(mutex_) = rpc::kInvalidTaskId;
  // The master leader that the copy's thread found last. Push requests go to it.
  HostPort master_leader_ GUARDED_BY(mutex_);
  // A push request did not reach the master leader at this address; the copy's thread looks for
  // the leader again.
  std::optional<HostPort> unreachable_master_leader_ GUARDED_BY(mutex_);
  // The peer whose shutdown StartShutdown started.
  tablet::TabletPeerPtr shutting_down_peer_ GUARDED_BY(mutex_);
  std::atomic<bool> stop_{false};

  scoped_refptr<Thread> thread_;
};

}  // namespace tserver
}  // namespace yb
