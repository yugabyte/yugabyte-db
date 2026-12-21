//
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
//

#include "yb/tserver/ts_local_lock_manager.h"

#include "yb/client/client.h"

#include "yb/docdb/docdb.h"
#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/object_lock_manager.h"
#include "yb/docdb/object_lock_shared_state_manager.h"

#include "yb/master/master_ddl.pb.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/poller.h"

#include "yb/server/server_base.h"

#include "yb/tserver/local_catalog_copy.h"
#include "yb/tserver/service_util.h"
#include "yb/tserver/tserver_error.h"
#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/dist_trace.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/trace.h"
#include "yb/util/unique_lock.h"

using namespace std::literals;
DECLARE_bool(dump_lock_keys);
DECLARE_bool(ysql_yb_enable_invalidation_messages);

DEFINE_NON_RUNTIME_int64(olm_poll_interval_ms, 100,
    "Poll interval for Object lock Manager. Waiting requests that are unblocked by other release "
    "requests are independent of this interval since the release schedules unblocking of potential "
    "waiters. Yet this might help release timedout requests soon and also avoid probable issues "
    "with the signaling mechanism if any.");

DEPRECATE_FLAG(int32, ysql_max_retries_for_release_object_lock_requests, "07_2025");

DEFINE_test_flag(bool, block_acquires_to_simulate_out_of_order, false,
    "Will cause the acquire objects codepath to block indefinitely, until "
    " the gflag TEST_release_blocked_acquires is set to true. ");
DEFINE_test_flag(bool, release_blocked_acquires_to_simulate_out_of_order, false,
    "Will cause the blocked acquire objects handling to unblock");
DEFINE_test_flag(uint64, delay_release_locks_ms, 0,
    "Will delay all object lock release requests by set milliseconds.");
DEFINE_test_flag(bool, make_global_lock_release_async, false,
    "Will fallback to async mode for global lock release path");

DECLARE_int32(tserver_yb_client_default_timeout_ms);
DECLARE_uint64(refresh_waiter_timeout_ms);

namespace yb::tserver {

YB_STRONGLY_TYPED_BOOL(WaitForBootstrap);

namespace {

void ReleaseWithRetriesGlobalNow(
    yb::client::YBClient& client, std::weak_ptr<TSLocalLockManager> lock_manager_weak,
    const std::shared_ptr<master::ReleaseObjectLocksGlobalRequestPB>& release_req,
    std::optional<StdStatusCallback>&& opt_cb = std::nullopt, int attempt = 1) {
  // Practically speaking, if the TServer cannot reach the master/leader for the ysql lease
  // interval it can safely give up. The Master is responsible for cleaning up the locks for any
  // tserver that loses its lease. We have additional retries just to be safe. Also the timeout
  // used here defaults to 60s, which is much larger than the default lease interval of 28sec.
  // Even if the lease interval were changed to something much larger, it is ok because the
  // release request will be retried as long as the ts local lock manager is live.
  auto deadline =
      MonoTime::Now() + MonoDelta::FromMilliseconds(FLAGS_tserver_yb_client_default_timeout_ms);
  auto ptr = lock_manager_weak.lock();
  if (!ptr) {
    LOG(INFO) << "Session is no longer valid. Most likely lease epoch "
              << release_req->lease_epoch() << " is not valid. Will not retry "
              << " Release request " << (VLOG_IS_ON(2) ? release_req->ShortDebugString() : "");
    if (opt_cb) {
      (*opt_cb)(Status::OK());
    }
    return;
  } else if (ptr->IsShutdownInProgress()) {
    LOG(INFO) << "Shutdown in progress. Will not retry "
              << " Release request " << (VLOG_IS_ON(2) ? release_req->ShortDebugString() : "");
    if (opt_cb) {
      (*opt_cb)(Status::OK());
    }
    return;
  }
  client.ReleaseObjectLocksGlobalAsync(
      *release_req,
      [&client, lock_manager_weak, release_req, attempt, opt_cb](const Status& s) {
        if (s.ok()) {
          VLOG(1) << "Release global request done. "
                  << (VLOG_IS_ON(2) ? release_req->ShortDebugString() : "");
        } else {
          VLOG_WITH_FUNC(1) << "Release global locks failed. Will retry async."
                            << " attempt : " << attempt << " status " << s
                            << (VLOG_IS_ON(2) ? release_req->ShortDebugString() : "");
          ReleaseWithRetriesGlobalNow(
              client, lock_manager_weak, release_req, std::nullopt /* callback */, attempt + 1);
        }
        // Execute the callback immaterial of success/failure. In case of failure, we fallback
        // to async global locks release semantics.
        if (opt_cb) {
          (*opt_cb)(s);
        }
      },
      ToCoarse(deadline));
}

void ReleaseObjectLocksForLostMessages(
    std::reference_wrapper<yb::client::YBClient> client,
    std::weak_ptr<TSLocalLockManager> lock_manager_weak,
    const std::shared_ptr<master::ReleaseObjectLocksGlobalRequestPB>& release_req,
    const Status& status) {
  // Fires at the acquire deadline, long after the DDL finished; must not extend the DDL's trace.
  auto detach_token = dist_trace::DetachTraceContext();
  if (!status.ok()) {
    LOG_WITH_FUNC(ERROR) << "Aborting Release request"
                         << (VLOG_IS_ON(1) ? release_req->ShortDebugString() : "") << " due to "
                         << status;
    return;
  }
  VLOG_WITH_FUNC(1) << " for : " << release_req->ShortDebugString();
  ReleaseWithRetriesGlobalNow(client.get(), lock_manager_weak, release_req);
}

Result<std::vector<const tserver::AcquireObjectLockRequestPB*>>
TopoSortByBackgroundTxnDependency(const tserver::DdlLockEntriesPB& entries) {
  // Map of lock entries keyed by their owner/transaction id.
  std::unordered_map<std::string, std::vector<const tserver::AcquireObjectLockRequestPB*>>
      entries_by_txn;
  // Map of transactions list that depend on the keyed transaction i.e. locks of the keyed txn
  // have to be replayed prior to replaying the txns in the value list.
  std::unordered_map<std::string, std::vector<std::string>> txn_dependents;
  // Map with key as txn and value as its background txn.
  std::unordered_map<std::string, std::string> bg_txn_map;
  // Map to track in degree of each txn for topologically sorting the dependencies.
  std::unordered_map<std::string, size_t> in_degree;

  // 1. A transaction can have multiple lock entries corresponding to multiple subtxns.
  // 2. A transaction can have at most one background transaction.
  // 3. The background transaction itself could have released the locks and be inactive.
  for (const auto& req : entries.lock_entries()) {
    auto txn_id = req.txn_id();
    entries_by_txn[txn_id].push_back(&req);
    in_degree.try_emplace(txn_id, 0);

    if (!req.background_transaction_id().empty()) {
      auto bg_txn_id = req.background_transaction_id();
      if (bg_txn_map.emplace(txn_id, bg_txn_id).second) {
        txn_dependents[bg_txn_id].push_back(txn_id);
        in_degree[txn_id]++;
      }
      in_degree.try_emplace(bg_txn_id, 0);
    }
  }

  std::deque<std::string> queue;
  for (const auto& [txn_id, deg] : in_degree) {
    if (deg == 0) {
      queue.push_back(txn_id);
    }
  }

  std::vector<const tserver::AcquireObjectLockRequestPB*> result;
  result.reserve(entries.lock_entries_size());
  auto drain_queue = [&]() {
    while (!queue.empty()) {
      auto txn_id = std::move(queue.front());
      queue.pop_front();
      auto it = entries_by_txn.find(txn_id);
      if (it != entries_by_txn.end()) {
        for (const auto* req : it->second) {
          result.push_back(req);
        }
      }
      auto dep_it = txn_dependents.find(txn_id);
      if (dep_it != txn_dependents.end()) {
        for (const auto& dep_txn_id : dep_it->second) {
          if (--in_degree[dep_txn_id] == 0) {
            queue.push_back(dep_txn_id);
          }
        }
      }
    }
  };
  drain_queue();

  // Handle 2-length cycles as either replay order is valid. Such edges are expected during
  // CREATE INDEX, where the kPlain and kPgSession txns each declare the other as their bg txn.
  for (auto& [txn_id, deg] : in_degree) {
    if (deg != 1) {
      continue;
    }
    auto bg_it = bg_txn_map.find(txn_id);
    if (bg_it == bg_txn_map.end()) {
      continue;
    }
    const auto& bg_txn_id = bg_it->second;
    if (in_degree[bg_txn_id] != 1) {
      continue;
    }
    auto peer_bg_it = bg_txn_map.find(bg_txn_id);
    if (peer_bg_it != bg_txn_map.end() && peer_bg_it->second == txn_id) {
      deg = 0;
      queue.push_back(txn_id);
    }
  }
  drain_queue();

  SCHECK_EQ(
      result.size(), static_cast<size_t>(entries.lock_entries_size()), IllegalState,
      "Expected to see all entries in topologically sorted vector of bootstrap entries");
  return result;
}

}  // namespace

class TSLocalLockManager::Impl {
 public:
  Impl(
      const server::ClockPtr& clock, TabletServerIf* tablet_server,
      server::RpcServerBase& messenger_server, ThreadPool* thread_pool,
      const MetricEntityPtr& metric_entity, std::shared_ptr<ObjectLockTracker> lock_tracker,
      docdb::ObjectLockSharedStateManager* shared_manager)
      : clock_(clock), server_(tablet_server), messenger_base_(messenger_server),
        object_lock_manager_(thread_pool, messenger_server, metric_entity, shared_manager),
        poller_("TSLocalLockManager", std::bind(&Impl::Poll, this)) {
    if (lock_tracker) {
      lock_tracker_ = std::move(lock_tracker);
    } else {
      lock_tracker_ = std::make_shared<ObjectLockTracker>();
    }
  }

  ~Impl() = default;

  void TrackDeadlineForGlobalAcquire(
      const TransactionId& txn_id, const SubTransactionId& subtxn_id,
      CoarseTimePoint apply_after_ht) {
    std::lock_guard l(mutex_);
    max_deadline_across_acquires_[txn_id][subtxn_id] =
        std::max(apply_after_ht, max_deadline_across_acquires_[txn_id][subtxn_id]);
  }

  std::optional<CoarseTimePoint> MaxDeadlineForTxn(
      const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id) {
    std::lock_guard l(mutex_);
    auto it = max_deadline_across_acquires_.find(txn_id);
    if (it == max_deadline_across_acquires_.end()) {
      return std::nullopt;
    }
    if (subtxn_id.has_value()) {
      // If subtxn_id is provided, we release only that specific subtransaction.
      auto sub_it = it->second.find(*subtxn_id);
      if (sub_it == it->second.end()) {
        return std::nullopt;
      }
      return sub_it->second;
    }
    // If subtxn_id is not provided, we release all subtransactions for this txn.
    // This is useful when we want to release all locks for a txn that has lost messages.
    auto& max_deadline_map = it->second;
    // There should be at least one subtransaction, as we expect CleanupMaxDeadlineForTxn to
    // delete the entry if there are no subtransactions left.
    DCHECK(!max_deadline_map.empty())
        << "No subtransactions found for txn_id: " << txn_id.ToString();
    // Get the max max_deadline for all subtxns.
    auto max_deadline = max_deadline_map.begin()->second;
    for (auto& [_, subtxn_max_deadline] : max_deadline_map) {
      if (subtxn_max_deadline > max_deadline) {
        max_deadline = subtxn_max_deadline;
      }
    }
    return max_deadline;
  }

  void CleanupMaxDeadlineForTxn(
      const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id) {
    std::lock_guard l(mutex_);
    auto it = max_deadline_across_acquires_.find(txn_id);
    if (it == max_deadline_across_acquires_.end()) {
      return;
    }

    if (!subtxn_id.has_value()) {
      // If subtxn_id is not provided, we release all subtransactions for this txn.
      // This is useful when we want to release all locks for a txn that has lost messages.
      max_deadline_across_acquires_.erase(it);
      return;
    }

    auto& subtxn_map = it->second;
    subtxn_map.erase(*subtxn_id);
    if (subtxn_map.empty()) {
      max_deadline_across_acquires_.erase(it);
    }
  }

  void ScheduleReleaseForLostMessages(
      yb::client::YBClient& client, std::weak_ptr<TSLocalLockManager> lock_manager_weak,
      const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id,
      const std::shared_ptr<master::ReleaseObjectLocksGlobalRequestPB>& release_req) {
    auto apply_after_ht = MaxDeadlineForTxn(txn_id, subtxn_id);
    if (!apply_after_ht) {
      return;
    }
    messenger_base_.messenger()->scheduler().Schedule(
        std::bind(
            ReleaseObjectLocksForLostMessages, std::reference_wrapper<client::YBClient>(client),
            lock_manager_weak, release_req, std::placeholders::_1),
        ToSteady(*apply_after_ht));
    // A release naming specific objects leaves the subtxn's other locks held. Keep the subtxn's
    // deadlines so that the later release of those locks schedules its own lost-message retry.
    // Each named release in the subtxn hence schedules a retry at the same deadline.
    if (release_req->object_locks().empty()) {
      CleanupMaxDeadlineForTxn(txn_id, subtxn_id);
    }
  }

  Status CheckRequestForDeadline(const tserver::AcquireObjectLockRequestPB& req) {
    TRACE_FUNC();
    server::UpdateClock(req, clock_.get());
    auto now_ht = clock_->Now();
    if (req.has_ignore_after_hybrid_time() && req.ignore_after_hybrid_time() <= now_ht.ToUint64()) {
      VLOG(2) << "Ignoring request which is past its deadline: " << req.DebugString() << " now_ht "
              << now_ht << " now_ht.ToUint64() " << now_ht.ToUint64();
      return STATUS_FORMAT(IllegalState, "Ignoring request which is past its deadline.");
    }
    return Status::OK();
  }

  Status CheckRequestorLeaseEpoch(const std::string& uuid, uint64_t lease_epoch) const
      EXCLUDES(max_seen_lease_epoch_mutex_) {
    auto max_seen_lease_epoch = GetMaxSeenLeaseEpoch(uuid);
    if (lease_epoch < max_seen_lease_epoch) {
      TRACE("Requestor has an old lease epoch, rejecting the request.");
      return STATUS_FORMAT(
          InvalidArgument,
          "Requestor has a lease epoch of $0 but the latest valid lease epoch for "
          "this tserver is $1",
          lease_epoch, max_seen_lease_epoch);
    }
    return Status::OK();
  }

  void ApplyLeaseEpochFloors(
      const google::protobuf::RepeatedPtrField<tserver::LeaseEpochFloorPB>& floors)
      EXCLUDES(mutex_) {
    TRACE_FUNC();
    for (const auto& floor : floors) {
      if (floor.session_host_uuid().empty() || !floor.ignore_lease_epochs_before()) {
        continue;
      }
      UpdateLeaseEpochIfNecessary(floor.session_host_uuid(), floor.ignore_lease_epochs_before());
    }
  }

  Status CheckShutdown() const {
    return shutdown_
        ? STATUS_FORMAT(ShutdownInProgress, "Object Lock Manager Shutdown") : Status::OK();
  }

  Status AcquireObjectLocks(
      const tserver::AcquireObjectLockRequestPB& req, CoarseTimePoint deadline,
      WaitForBootstrap wait) {
    Synchronizer synchronizer;
    DoAcquireObjectLocksAsync(req, deadline, synchronizer.AsStdStatusCallback(), wait);
    return synchronizer.Wait();
  }

  void DoAcquireObjectLocksAsync(
      const tserver::AcquireObjectLockRequestPB& req, CoarseTimePoint deadline,
      StdStatusCallback&& callback, WaitForBootstrap wait) {
    auto s = PrepareAndExecuteAcquire(req, deadline, callback, wait);
    if (!s.ok()) {
      VLOG_WITH_FUNC(1) << "failed with " << s;
      callback(s);
    }
  }

  void WaitIfNecessaryForSimulatingOutOfOrderRequestsInTests(
      const tserver::AcquireObjectLockRequestPB& req, CoarseTimePoint& deadline) {
    if (!FLAGS_TEST_block_acquires_to_simulate_out_of_order) {
      VLOG_WITH_FUNC(3) << "Disabled.";
      return;
    }

    VLOG(1) << "Blocking acquire request to simulate out-of-order requests: "
            << req.ShortDebugString();
    TRACE("Blocking acquire request to simulate out-of-order requests");
    const auto wait_start = CoarseMonoClock::Now();
    while (!FLAGS_TEST_release_blocked_acquires_to_simulate_out_of_order) {
      constexpr auto kSpinWait = 100ms;
      VLOG(2) << Format("Blocking $0 for $1", __func__, kSpinWait);
      SleepFor(kSpinWait);
    }
    TRACE("Unblocked acquire request");
    const auto now = CoarseMonoClock::Now();
    const auto spin_wait_duration = now - wait_start;
    const auto previous_deadline = deadline;
    // Update the deadline so that this request does not get rejected later on due
    // to the delay caused here.
    deadline = previous_deadline + spin_wait_duration;
    VLOG(1) << "Unblocking acquire request. Updated deadline from "
            << ToStringRelativeToNow(previous_deadline, now)
            << " to " << ToStringRelativeToNow(deadline, now);
  }

  Status WaitUntilBootstrapped(CoarseTimePoint deadline) {
    VLOG_IF(1, !is_bootstrapped_) << "Waiting until object lock manager is bootstrapped.";
    return Wait(
        [this]() -> bool {
          bool ret = is_bootstrapped_;
          VTRACE(2, "Is bootstrapped: $0", ret ? "true" : "false");
          return ret;
        },
        deadline, "Waiting to Bootstrap.");
  }

  Status PrepareAndExecuteAcquire(
      const tserver::AcquireObjectLockRequestPB& req, CoarseTimePoint deadline,
      StdStatusCallback& callback, WaitForBootstrap wait) {
    TRACE_FUNC();
    RETURN_NOT_OK(CheckShutdown());
    auto txn = VERIFY_RESULT(FullyDecodeTransactionId(req.txn_id()));
    TransactionId background_transaction_id = TransactionId::Nil();
    if (!req.background_transaction_id().empty()) {
      background_transaction_id = VERIFY_RESULT(
          FullyDecodeTransactionId(req.background_transaction_id()));
    }
    docdb::ObjectLockOwner object_lock_owner(txn, req.subtxn_id());
    VLOG(3) << object_lock_owner.ToString() << " Acquiring lock : " << req.ShortDebugString();
    if (wait) {
      RETURN_NOT_OK(WaitUntilBootstrapped(deadline));
    }
    TRACE("Through wait for bootstrap.");
    WaitIfNecessaryForSimulatingOutOfOrderRequestsInTests(req, deadline);
    auto add_to_in_progress =
        std::make_shared<ScopedAddToInProgressTxns>(this, ToString(txn), deadline);
    RETURN_NOT_OK(add_to_in_progress->status());
    ApplyLeaseEpochFloors(req.lease_epoch_floors());
    RETURN_NOT_OK(CheckRequestForDeadline(req));
    // The requestor's own floor needs no update here: on tservers, master's floors (with a global
    // lock fanout, or in the lock bootstrap) already cover it, and master validates the requestor's
    // exact lease epoch before acquiring in its own lock manager.
    RETURN_NOT_OK(CheckRequestorLeaseEpoch(req.session_host_uuid(), req.lease_epoch()));

    auto keys_to_lock = VERIFY_RESULT(DetermineObjectsToLock(req.object_locks()));

    DVLOG_WITH_FUNC(4) << "Dumping before acquire : " << DumpLocksToHtml();
    // Track all locks as waiting
    std::vector<ObjectLockContext> lock_contexts;
    lock_contexts.reserve(req.object_locks_size());
    for (const auto& object_lock : req.object_locks()) {
      lock_contexts.emplace_back(
          txn, req.subtxn_id(), object_lock.database_oid(), object_lock.relation_oid(),
          object_lock.object_oid(), object_lock.object_sub_oid(), object_lock.lock_type());
    }
    lock_tracker_->TrackLocks(lock_contexts, ObjectLockState::WAITING, clock_->Now());

    LOG_IF_WITH_FUNC(DFATAL, req.status_tablet().empty())
        << "Expected non-empty status tablet for lock req: " << req.ShortDebugString()
        << ". Could lead to tserver crash if this lock blocks other requests.";
    object_lock_manager_.Lock(
      docdb::LockData{
          .key_to_lock = std::move(keys_to_lock),
          .deadline = std::min(
              deadline,
              (CoarseTimePoint) (CoarseMonoClock::Now() + FLAGS_refresh_waiter_timeout_ms * 1ms)),
          .object_lock_owner = std::move(object_lock_owner),
          .status_tablet = req.status_tablet(),
          .start_time = MonoTime::FromUint64(req.propagated_hybrid_time()),
          .background_transaction_id = background_transaction_id,
          .callback = [this, lock_contexts = std::move(lock_contexts), cb = std::move(callback),
                       weak_in_progress = std::weak_ptr(add_to_in_progress)](Status status) {
            if (status.ok()) {
              DVLOG_WITH_FUNC(3) << "Dumping after locks were acquired : " << DumpLocksToHtml();
              lock_tracker_->TrackLocks(lock_contexts, ObjectLockState::GRANTED);
            } else {
              DVLOG_WITH_FUNC(3) << "Lock acquire failed for " << yb::ToString(lock_contexts)
                                << " with " << status << " current state : "
                                << DumpLocksToHtml();
              lock_tracker_->UntrackLocks(lock_contexts);
            }
            // Still alive if PrepareAndExecuteAcquire hasn't returned, e.g. Lock calling back
            // inline. Leave the in-progress scope before running the caller's callback: it may
            // take locks held by a thread waiting in Shutdown for that scope to end.
            if (auto in_progress = weak_in_progress.lock()) {
              in_progress->ReleaseIfHeld();
            }
            cb(status);
          }
      });
    return Status::OK();
  }

  Status WaitToApplyIfNecessary(
      const tserver::ReleaseObjectLockRequestPB& req, CoarseTimePoint deadline) {
    server::UpdateClock(req, clock_.get());
    if (!req.has_apply_after_hybrid_time()) {
      return Status::OK();
    }
    auto sleep_until = HybridTime(req.apply_after_hybrid_time());
    RETURN_NOT_OK(WaitUntil(clock_.get(), sleep_until, deadline));
    return Status::OK();
  }

  class ScopedAddToInProgressTxns {
   public:
    ScopedAddToInProgressTxns(Impl* impl, const std::string& txn_id, CoarseTimePoint deadline)
        : impl_(impl), txn_id_(txn_id) {
      status_ = impl_->AddToInProgressTxns(txn_id, deadline);
    }

    ~ScopedAddToInProgressTxns() {
      ReleaseIfHeld();
    }

    // Can race between an acquire's callback, run by a resumed waiter, and the destructor.
    void ReleaseIfHeld() {
      if (status_.ok() && !released_.exchange(true)) {
        impl_->RemoveFromInProgressTxns(txn_id_);
      }
    }

    Status status() const {
      return status_;
    }

   private:
    Impl* impl_;
    std::string txn_id_;
    Status status_;
    std::atomic<bool> released_{false};
  };

  Result<docdb::TxnBlockedTableLockRequests> ReleaseObjectLocks(
      const tserver::ReleaseObjectLockRequestPB& req, CoarseTimePoint deadline) {
    AtomicFlagSleepMs(&FLAGS_TEST_delay_release_locks_ms);
    RETURN_NOT_OK(CheckShutdown());
    RETURN_NOT_OK(WaitUntilBootstrapped(deadline));
    auto txn = VERIFY_RESULT(FullyDecodeTransactionId(req.txn_id()));
    VLOG(3) << "Releasing locks for txn: " << txn.ToString()
            << " and subtxn: " << req.subtxn_id()
            << " with incoming rpc request: " << ReleaseObjectLockRequestForLog(req);

    auto ignore_lease_epochs_before =
        std::max(req.ignore_lease_epochs_before(), req.lease_epoch());
    UpdateLeaseEpochIfNecessary(req.session_host_uuid(), ignore_lease_epochs_before);
    RETURN_NOT_OK(WaitToApplyIfNecessary(req, deadline));
    ScopedAddToInProgressTxns add_to_in_progress{this, ToString(txn), deadline};
    RETURN_NOT_OK(add_to_in_progress.status());
    // Neither publish the versions nor unlock until this tserver's copy of the system catalog holds
    // the DDL. The wait is bounded, since it holds the release among the in-progress txns.
    if (req.has_local_catalog_min_safe_time()) {
      if (auto* copy = server_->local_catalog_copy()) {
        const HybridTime min_safe_time(req.local_catalog_min_safe_time());
        if (copy->GateRelease(min_safe_time, req.local_catalog_changes(), deadline) ==
                LocalCatalogGateResult::kBehind) {
          return STATUS_FORMAT(
              TryAgain, "Local catalog copy has not reached $0", min_safe_time)
              .CloneAndAddErrorCode(TabletServerError(TabletServerErrorPB::LOCAL_CATALOG_BEHIND));
        }
      }
    }
    // In case of exclusive locks, invalidate the db table cache before releasing them.
    if (req.has_db_catalog_version_data()) {
      if (FLAGS_ysql_yb_enable_invalidation_messages && req.has_db_catalog_inval_messages_data()) {
        VLOG(4) << "Received inval msgs during lock release "
        << tserver::CatalogInvalMessagesDataDebugString(req.db_catalog_inval_messages_data());

        server_->SetYsqlDBCatalogVersionsWithInvalMessages(
          req.db_catalog_version_data(),
          req.db_catalog_inval_messages_data());
      } else {
        VLOG(4) << "Received cat version without inval msgs during lock release "
                << req.db_catalog_version_data().ShortDebugString();
        server_->SetYsqlDBCatalogVersions(req.db_catalog_version_data());
        // If we only have catalog versions but not invalidation messages, it means that
        // the master lock release request was only able to read pg_yb_catalog_version,
        // but the reading of pg_yb_invalidation_messages failed.
        // Clear the fingerprint so that next heartbeat response from master
        // can read pg_yb_invalidation_messages again.
        server_->ResetCatalogVersionsFingerprint();
      }
    }

    if (req.object_locks_size() > 0) {
      auto keys_to_release = VERIFY_RESULT(DetermineObjectsToLock(req.object_locks()));
      object_lock_manager_.UnlockObjectsForSession(txn, std::move(keys_to_release));
      // Return value is immaterial for session lock release request
      return docdb::TxnBlockedTableLockRequests(false);
    }
    docdb::ObjectLockOwner object_lock_owner(txn, req.subtxn_id());
    auto was_a_blocker = object_lock_manager_.Unlock(object_lock_owner);
    lock_tracker_->UntrackAllLocks(txn, req.subtxn_id());
    return was_a_blocker;
  }

  void WaitForLockersAsync(
      const google::protobuf::RepeatedPtrField<docdb::ObjectLockPB>& object_locks,
      CoarseTimePoint deadline,
      StdStatusCallback&& callback,
      const TransactionId& background_txn_id,
      const TabletId& background_txn_status_tablet) {
    auto s = CheckShutdown();
    if (!s.ok()) {
      callback(s);
      return;
    }
    s = WaitUntilBootstrapped(deadline);
    if (!s.ok()) {
      callback(s);
      return;
    }
    auto keys_to_check = DetermineObjectsToLock(object_locks);
    if (!keys_to_check.ok()) {
      callback(keys_to_check.status());
      return;
    }
    if (keys_to_check->lock_batch.empty()) {
      callback(Status::OK());
      return;
    }
    object_lock_manager_.WaitForConflictingLockers(
        *keys_to_check, std::move(callback), deadline, background_txn_id,
        background_txn_status_tablet);
  }

  void Poll() {
    object_lock_manager_.Poll();
  }

  void Start(docdb::LocalWaitingTxnRegistry* waiting_txn_registry) {
    object_lock_manager_.Start(waiting_txn_registry);
    poller_.Start(
        &messenger_base_.messenger()->scheduler(), 1ms * FLAGS_olm_poll_interval_ms);
  }

  void EnableSharedLockState() {
    object_lock_manager_.EnableSharedLockState();
  }

  void Shutdown() {
    shutdown_ = true;
    poller_.Shutdown();
    {
      yb::UniqueLock<LockType> lock(mutex_);
      if (complete_shutdown_started_) {
        return;
      }
      complete_shutdown_started_ = true;
      while (!txns_in_progress_.empty()) {
        WaitOnConditionVariableUntil(&cv_, &lock, CoarseMonoClock::Now() + 5s);
        LOG_WITH_FUNC(WARNING)
            << Format("Waiting for $0 in progress requests at the OLM", txns_in_progress_.size());
      }
    }
    object_lock_manager_.Shutdown();
  }

  void StartShutdown() {
    shutdown_ = true;
    poller_.Pause();
  }

  void UpdateLeaseEpochIfNecessary(const std::string& uuid, uint64_t lease_epoch)
      EXCLUDES(max_seen_lease_epoch_mutex_) {
    TRACE_FUNC();
    std::lock_guard lock(max_seen_lease_epoch_mutex_);
    auto it = max_seen_lease_epoch_.find(uuid);
    if (it == max_seen_lease_epoch_.end()) {
      max_seen_lease_epoch_[uuid] = lease_epoch;
    } else {
      it->second = std::max(it->second, lease_epoch);
    }
  }

  uint64_t GetMaxSeenLeaseEpoch(const std::string& uuid) const
      EXCLUDES(max_seen_lease_epoch_mutex_) {
    SharedLock lock(max_seen_lease_epoch_mutex_);
    auto it = max_seen_lease_epoch_.find(uuid);
    if (it != max_seen_lease_epoch_.end()) {
      return it->second;
    }
    return 0;
  }

  Status AddToInProgressTxns(const std::string& txn_id, const CoarseTimePoint& deadline)
      EXCLUDES(mutex_) {
    TRACE_FUNC();
    yb::UniqueLock lock(mutex_);
    while (txns_in_progress_.find(txn_id) != txns_in_progress_.end()) {
      if (deadline <= CoarseMonoClock::Now()) {
        LOG(WARNING) << "Failed to add txn " << txn_id << " to in progress txns until deadline: "
                     << ToString(deadline);
        TRACE("Failed to add by deadline.");
        return STATUS_FORMAT(
            TryAgain, "Failed to add txn $0 to in progress txns until deadline: $1", txn_id,
            deadline);
      }
      if (deadline != CoarseTimePoint::max()) {
        WaitOnConditionVariableUntil(&cv_, &lock, deadline);
      } else {
        WaitOnConditionVariable(&cv_, &lock);
      }
    }
    txns_in_progress_.insert(txn_id);
    TRACE("Added");
    return Status::OK();
  }

  void RemoveFromInProgressTxns(const std::string& txn_id) EXCLUDES(mutex_) {
    TRACE_FUNC();
    {
      std::lock_guard lock(mutex_);
      txns_in_progress_.erase(txn_id);
    }
    TRACE("Removed from in progress txn.");
    cv_.notify_all();
  }

  void MarkBootstrapped() {
    is_bootstrapped_ = true;
  }

  bool IsBootstrapped() const {
    return is_bootstrapped_;
  }

  size_t TEST_GrantedLocksSize() {
    return object_lock_manager_.TEST_GrantedLocksSize();
  }

  size_t TEST_WaitingLocksSize() {
    return object_lock_manager_.TEST_WaitingLocksSize();
  }

  std::unordered_map<docdb::ObjectLockPrefix, docdb::LockState>
      TEST_GetLockStateMapForTxn(TransactionId txn) const {
    return object_lock_manager_.TEST_GetLockStateMapForTxn(txn);
  }

  TabletId TEST_GetStatusTabletForTxn(TransactionId txn) const {
    return object_lock_manager_.TEST_GetStatusTabletForTxn(txn);
  }

  std::string DumpLocksToHtml() {
    std::stringstream output;
    DumpLocksToHtml(output);
    return output.str();
  }

  void DumpLocksToHtml(std::ostream& out) {
    object_lock_manager_.DumpStatusHtml(out);
  }

  Status BootstrapDdlObjectLocks(const tserver::DdlLockEntriesPB& entries) {
    VLOG(2) << __func__ << " using " << yb::ToString(entries.lock_entries());
    if (IsBootstrapped()) {
      return STATUS(IllegalState, "TSLocalLockManager is already bootstrapped.");
    }
    // This call should not block on anything.
    //
    // Topologically sort entries so that locks of A txns's background transaction are always
    // acquired first. Else, it could lead to false conflicts during bootstrap of lock manager.
    auto sorted = VERIFY_RESULT(TopoSortByBackgroundTxnDependency(entries));
    for (const auto* acquire_req : sorted) {
      auto s = AcquireObjectLocks(
          *acquire_req, CoarseMonoClock::Now() + 1s, tserver::WaitForBootstrap::kFalse);
      if (!s.ok()) {
        LOG(WARNING) << "Bootstrap of object lock manager failed with status " << s
                     << ". Entries: " << yb::ToString(entries.lock_entries());
        return s;
      }
    }
    ApplyLeaseEpochFloors(entries.lease_epoch_floors());
    MarkBootstrapped();
    VLOG_WITH_FUNC(2) << "success.";
    return Status::OK();
  }

  server::ClockPtr clock() const { return clock_; }

  void PopulateObjectLocks(
      google::protobuf::RepeatedPtrField<ObjectLockInfoPB>* object_lock_infos) {
    // We need to load and track the fastpath object locks from shared memory first
    object_lock_manager_.ConsumePendingSharedLockRequests();
    lock_tracker_->PopulateObjectLocks(object_lock_infos);

    // The tracker only knows granted/waiting state; overlay the blocker information (which the
    // ObjectLockManager computes for deadlock detection) so that pg_locks can report which
    // transactions are blocking a waiting object lock.
    std::unordered_map<docdb::ObjectLockOwner, std::vector<TransactionId>> blockers_by_owner;
    object_lock_manager_.PopulateObjectLockWaiterBlockers(blockers_by_owner);
    if (blockers_by_owner.empty()) {
      return;
    }
    for (auto& lock_info : *object_lock_infos) {
      if (lock_info.lock_state() != ObjectLockState::WAITING) {
        continue;
      }
      auto txn_id = FullyDecodeTransactionId(lock_info.transaction_id());
      LOG_IF(DFATAL, !txn_id.ok()) <<  "Failed to decode txn id:" << txn_id.status();
      auto it = blockers_by_owner.find(
          docdb::ObjectLockOwner{*txn_id, lock_info.subtransaction_id()});
      if (it == blockers_by_owner.end()) {
        continue;
      }
      for (const auto& blocker_id : it->second) {
        lock_info.add_blocking_txn_ids(blocker_id.data(), blocker_id.size());
      }
    }
  }

  void UpdateStatusTablet(TransactionId txn_id, const TabletId& status_tablet) {
    object_lock_manager_.UpdateStatusTablet(txn_id, status_tablet);
  }

  void TEST_ConsumePendingSharedLockRequests() {
    object_lock_manager_.ConsumePendingSharedLockRequests();
  }

 private:
  const server::ClockPtr clock_;
  std::atomic_bool is_bootstrapped_{false};
  // Separate from mutex_, so that the per-op lease epoch checks on the YSQL read, write and commit
  // paths take only a shared lock.  Nothing under mutex_ reads the map.
  mutable std::shared_mutex max_seen_lease_epoch_mutex_;
  std::unordered_map<std::string, uint64> max_seen_lease_epoch_
      GUARDED_BY(max_seen_lease_epoch_mutex_);
  std::unordered_set<std::string> txns_in_progress_ GUARDED_BY(mutex_);
  // This map tracks acquire requests by transaction/subtxn_id their
  // corresponding (max) deadline, so that we can launch a clean up task to
  // release any potential out-of-order locks past the deadline.
  std::unordered_map<TransactionId, std::unordered_map<SubTransactionId, CoarseTimePoint>>
      max_deadline_across_acquires_ GUARDED_BY(mutex_);
  std::condition_variable cv_;
  using LockType = std::mutex;
  LockType mutex_;
  TabletServerIf* server_;
  server::RpcServerBase& messenger_base_;
  docdb::ObjectLockManager object_lock_manager_;
  std::atomic<bool> shutdown_{false};
  bool complete_shutdown_started_ GUARDED_BY(mutex_) {false};
  rpc::Poller poller_;
  std::shared_ptr<ObjectLockTracker> lock_tracker_;
};

TSLocalLockManager::TSLocalLockManager(
    const server::ClockPtr& clock, TabletServerIf* tablet_server,
    server::RpcServerBase& messenger_server, ThreadPool* thread_pool,
    const MetricEntityPtr& metric_entity, std::shared_ptr<ObjectLockTracker> lock_tracker,
    docdb::ObjectLockSharedStateManager* shared_manager)
      : impl_(new Impl(
          clock, CHECK_NOTNULL(tablet_server), messenger_server, CHECK_NOTNULL(thread_pool),
          metric_entity, lock_tracker, shared_manager)) {}

TSLocalLockManager::~TSLocalLockManager() {}

void TSLocalLockManager::AcquireObjectLocksAsync(
    const tserver::AcquireObjectLockRequestPB& req, CoarseTimePoint deadline,
    StdStatusCallback&& callback) {
  impl_->DoAcquireObjectLocksAsync(req, deadline, std::move(callback), WaitForBootstrap::kTrue);
}

Result<docdb::TxnBlockedTableLockRequests> TSLocalLockManager::ReleaseObjectLocks(
    const tserver::ReleaseObjectLockRequestPB& req, CoarseTimePoint deadline) {
  DVLOG_WITH_FUNC(4) << "Dumping before release : " << impl_->DumpLocksToHtml();
  auto ret = impl_->ReleaseObjectLocks(req, deadline);
  DVLOG_WITH_FUNC(3) << "Dumping after release : " << impl_->DumpLocksToHtml();
  return ret;
}

void TSLocalLockManager::WaitForLockersAsync(
    const google::protobuf::RepeatedPtrField<docdb::ObjectLockPB>& object_locks,
    CoarseTimePoint deadline,
    StdStatusCallback&& callback,
    const TransactionId& background_txn_id,
    const TabletId& background_txn_status_tablet) {
  impl_->WaitForLockersAsync(
      object_locks, deadline, std::move(callback), background_txn_id,
      background_txn_status_tablet);
}

void TSLocalLockManager::Start(
    docdb::LocalWaitingTxnRegistry* waiting_txn_registry) {
  return impl_->Start(waiting_txn_registry);
}

void TSLocalLockManager::EnableSharedLockState() {
  return impl_->EnableSharedLockState();
}

void TSLocalLockManager::Shutdown() { impl_->Shutdown(); }

void TSLocalLockManager::StartShutdown() { impl_->StartShutdown(); }

bool TSLocalLockManager::IsShutdownInProgress() const {
  return !impl_->CheckShutdown().ok();
}

Status TSLocalLockManager::CheckRequestorLeaseEpoch(
    const std::string& uuid, uint64_t lease_epoch) const {
  return impl_->CheckRequestorLeaseEpoch(uuid, lease_epoch);
}

void TSLocalLockManager::DumpLocksToHtml(std::ostream& out) {
  return impl_->DumpLocksToHtml(out);
}

size_t TSLocalLockManager::TEST_GrantedLocksSize() {
  return impl_->TEST_GrantedLocksSize();
}

bool TSLocalLockManager::IsBootstrapped() const {
  return impl_->IsBootstrapped();
}

server::ClockPtr TSLocalLockManager::clock() const {
  return impl_->clock();
}

void TSLocalLockManager::PopulateObjectLocks(
    google::protobuf::RepeatedPtrField<ObjectLockInfoPB>* object_lock_infos) {
  impl_->PopulateObjectLocks(object_lock_infos);
}

void TSLocalLockManager::UpdateStatusTablet(TransactionId txn_id, const TabletId& tablet_id) {
  impl_->UpdateStatusTablet(txn_id, tablet_id);
}

size_t TSLocalLockManager::TEST_WaitingLocksSize() {
  return impl_->TEST_WaitingLocksSize();
}

Status TSLocalLockManager::BootstrapDdlObjectLocks(const tserver::DdlLockEntriesPB& entries) {
  return impl_->BootstrapDdlObjectLocks(entries);
}

void TSLocalLockManager::TEST_MarkBootstrapped() {
  impl_->MarkBootstrapped();
}

std::unordered_map<docdb::ObjectLockPrefix, docdb::LockState>
    TSLocalLockManager::TEST_GetLockStateMapForTxn(TransactionId txn) const {
  return impl_->TEST_GetLockStateMapForTxn(txn);
}

TabletId TSLocalLockManager::TEST_GetStatusTabletForTxn(TransactionId txn) const {
  return impl_->TEST_GetStatusTabletForTxn(txn);
}

std::optional<CoarseTimePoint> TSLocalLockManager::TEST_MaxDeadlineForTxn(
    const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id) {
  return impl_->MaxDeadlineForTxn(txn_id, subtxn_id);
}

void TSLocalLockManager::TrackDeadlineForGlobalAcquire(
    const TransactionId& txn_id, const SubTransactionId& subtxn_id,
    CoarseTimePoint apply_after_ht) {
  impl_->TrackDeadlineForGlobalAcquire(txn_id, subtxn_id, apply_after_ht);
}

void TSLocalLockManager::ScheduleReleaseForLostMessages(
    yb::client::YBClient& client, std::weak_ptr<TSLocalLockManager> lock_manager_weak,
    const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id,
    const std::shared_ptr<master::ReleaseObjectLocksGlobalRequestPB>& release_req) {
  impl_->ScheduleReleaseForLostMessages(client, lock_manager_weak, txn_id, subtxn_id, release_req);
}

void TSLocalLockManager::TEST_ConsumePendingSharedLockRequests() {
  impl_->TEST_ConsumePendingSharedLockRequests();
}

void ReleaseWithRetriesGlobal(
    yb::client::YBClient& client, std::weak_ptr<TSLocalLockManager> lock_manager_weak,
    const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id,
    const std::shared_ptr<master::ReleaseObjectLocksGlobalRequestPB>& release_req) {
  auto ptr = lock_manager_weak.lock();
  // If the lock manager is no longer available, we cannot proceed with the release.
  // This can happen if the LocalTServer has lost its lease.
  // In such cases, the LocalTServer need not attempt to release the locks.
  // The master will handle the cleanup of global locks for the expired lease epoch(s).
  if (!ptr) {
    return;
  }

  ptr->ScheduleReleaseForLostMessages(client, lock_manager_weak, txn_id, subtxn_id, release_req);

  std::optional<StdStatusCallback> opt_cb;
  std::shared_ptr<Synchronizer> shared_sync;
  const auto wait_for_completion = release_req->wait_for_completion() &&
                                   !PREDICT_FALSE(FLAGS_TEST_make_global_lock_release_async);
  if (wait_for_completion) {
    shared_sync = std::make_shared<Synchronizer>();
    opt_cb.emplace(Synchronizer::AsStdStatusCallback(shared_sync));
  }
  ReleaseWithRetriesGlobalNow(client, lock_manager_weak, release_req, std::move(opt_cb));
  if (wait_for_completion) {
    // In the case we aren't able to release the global locks inline, we ignore the error and
    // respond success to the user (giving up on the semantics of subsequent reads fully observing
    // all modified state if the new requested object locks aren't conflicting).
    WARN_NOT_OK(
        shared_sync->WaitFor(FLAGS_tserver_yb_client_default_timeout_ms * 1ms),
        "Not waiting in-line for release of global object locks, falling back to async release.");
  }
}

void AcquireObjectLockLocallyWithRetries(
    std::weak_ptr<TSLocalLockManager> lock_manager, AcquireObjectLockRequestPB&& req,
    CoarseTimePoint deadline, StdStatusCallback&& lock_cb,
    std::function<Status(CoarseTimePoint)> check_txn_running) {
  auto retry_cb = [lock_manager, req, lock_cb = std::move(lock_cb), deadline,
                   check_txn_running](const Status& s) mutable {
    if (!s.IsTryAgain()) {
      return lock_cb(s);
    }
    auto txn_status = check_txn_running(deadline);
    if (!txn_status.ok()) {
      // Transaction has already failed.
      return lock_cb(txn_status);
    }
    if (CoarseMonoClock::Now() < deadline) {
      return AcquireObjectLockLocallyWithRetries(
          lock_manager, std::move(req), deadline, std::move(lock_cb), check_txn_running);
    }
    return lock_cb(s);
  };
  auto shared_lock_manager = lock_manager.lock();
  if (!shared_lock_manager) {
    return retry_cb(STATUS_FORMAT(
        IllegalState,
        "TsLocalLockManager unavailable. Lease corresponding to this request/session has "
        "expired."));
  }
  shared_lock_manager->AcquireObjectLocksAsync(req, deadline, std::move(retry_cb));
}

std::string ReleaseObjectLockRequestForLog(const ReleaseObjectLockRequestPB& req) {
  if (!req.has_local_catalog_changes()) {
    return req.ShortDebugString();
  }
  auto copy = req;
  copy.clear_local_catalog_changes();
  return Format(
      "$0 local_catalog_changes: <$1 bytes>", copy.ShortDebugString(),
      req.local_catalog_changes().size());
}

}  // namespace yb::tserver
