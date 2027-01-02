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

#include "yb/master/object_lock_info_manager.h"

#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <algorithm>

#include <google/protobuf/util/message_differencer.h>

#include "yb/client/session.h"

#include "yb/common/common_flags.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/pg_catversions.h"
#include "yb/common/wire_protocol.h"
#include "yb/common/ysql_operation_lease.h"

#include "yb/gutil/casts.h"

#include "yb/master/async_rpc_tasks.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_error.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_ysql_lease.pb.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/ts_manager.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/poller.h"
#include "yb/rpc/rpc_context.h"

#include "yb/tserver/tserver.pb.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"
#include "yb/util/to_stream.h"
#include "yb/util/trace.h"

DEFINE_RUNTIME_uint64(master_ysql_operation_lease_ttl_ms, 30 * 1000,
                      "The lifetime of ysql operation lease extensions. The ysql operation lease "
                      "allows tservers to host pg sessions and serve reads and writes to user data "
                      "through the YSQL API.");
TAG_FLAG(master_ysql_operation_lease_ttl_ms, advanced);

DEFINE_RUNTIME_uint64(ysql_operation_lease_ttl_client_buffer_ms, 2 * 1000,
                      "The difference between the duration masters and tservers use for ysql "
                      "operation lease TTLs. This is non-zero to account for clock skew and give "
                      "tservers time to clean up their existing pg sessions before the master "
                      "leader ignores them for exclusive table lock requests.");
TAG_FLAG(ysql_operation_lease_ttl_client_buffer_ms, advanced);

DEFINE_NON_RUNTIME_uint64(object_lock_cleanup_interval_ms, 5000,
                          "The interval between runs of the background cleanup task for "
                          "table-level locks held by unresponsive TServers.");

DEFINE_RUNTIME_uint64(object_lock_release_retry_timeout_ms, 10000,
    "Deadline for each retry of a release request that the cleanup poller relaunches after an "
    "earlier attempt failed. Kept short so that a tserver which keeps failing releases is "
    "observed often enough to be fenced.");
TAG_FLAG(object_lock_release_retry_timeout_ms, advanced);

DEFINE_RUNTIME_uint64(object_lock_release_fence_after_ms, 60 * 1000,
    "Stop extending the ysql lease of a tserver that still has a live lease but has failed the "
    "same object lock release for at least this long. 0 disables fencing.");
TAG_FLAG(object_lock_release_fence_after_ms, advanced);

DEFINE_RUNTIME_uint32(object_lock_release_fence_min_failures, 5,
    "Minimum number of failed attempts of the same release to a tserver, in addition to "
    "object_lock_release_fence_after_ms, before the tserver's ysql lease is fenced.");
TAG_FLAG(object_lock_release_fence_min_failures, advanced);

DEFINE_RUNTIME_uint32(object_lock_release_fence_hold_off_lease_periods, 2,
    "After a fenced tserver's ysql lease expires, refuse it a new lease for this many multiples "
    "of master_ysql_operation_lease_ttl_ms.");
TAG_FLAG(object_lock_release_fence_hold_off_lease_periods, advanced);

DEFINE_RUNTIME_uint64(ysql_ddl_max_object_lock_deadline_secs, 10 * 60,
    "How long the master rejects acquires for a transaction after releasing all its object locks, "
    "when the release doesn't carry the transaction's latest acquire deadline (for instance a "
    "release done by the DDL verifier). The master never uses less than the default deadline of "
    "a global object lock acquire, derived from ysql_client_read_write_timeout_ms or "
    "client_read_write_timeout_ms, plus a buffer.");
TAG_FLAG(ysql_ddl_max_object_lock_deadline_secs, advanced);

DEFINE_test_flag(bool, skip_launch_release_request, false,
    "If true, skip launching the release request after persisting it to in progress requests.");

DEFINE_test_flag(bool, allow_unknown_txn_release_request, false,
    "If true, do not error out if a release request comes in for an unknown transaction.");

DEFINE_test_flag(bool, pause_obj_lock_release_before_persist, false,
    "If true, pause before persisting release request acked from all tservers.");

DEFINE_test_flag(bool, pause_obj_lock_acquire_before_persist, false,
    "If true, pause after an acquire request is granted by the master leader's local lock manager, "
    "before persisting it.");

DEFINE_test_flag(bool, pause_obj_lock_acquire_before_relaunch_check, false,
    "If true, pause after an acquire request is acked by all tservers, before checking whether "
    "the fanout must be relaunched for lease changes.");

DEFINE_test_flag(bool, fail_populate_db_catalog_info_on_release, false,
    "If true, fail reading the catalog versions for an object lock release, which defers it.");

DEFINE_test_flag(bool, fail_master_local_release_once, false,
    "If true, fail the next release in the master leader's local lock manager and reset the flag.");

DEFINE_test_flag(bool, skip_marking_ysql_leases_lost, false,
    "If true, the object lock cleanup poll doesn't mark expired ysql leases lost.");

DECLARE_bool(enable_heartbeat_pg_catalog_versions_cache);
DECLARE_int32(send_wait_for_report_interval_ms);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_enable_invalidation_messages);

namespace yb {
namespace master {

using namespace std::literals;
using namespace std::placeholders;
using server::MonitoredTaskState;
using tserver::AcquireObjectLockRequestPB;
using tserver::AcquireObjectLockResponsePB;
using tserver::ReleaseObjectLockRequestPB;
using tserver::ReleaseObjectLockResponsePB;
using tserver::WaitForLockersMultipleRequestPB;
using tserver::WaitForLockersMultipleResponsePB;
using tserver::TabletServerErrorPB;

namespace {

Status ValidateLockRequest(
    const AcquireObjectLockRequestPB& req,
    const std::optional<uint64_t>& requestor_latest_lease_epoch) {
  if (!req.subtxn_id()) {
    return STATUS_FORMAT(
        InvalidArgument, "subtxn_id not set for exclusive object lock req $0",
        req.ShortDebugString());
  }
  if (!requestor_latest_lease_epoch || req.lease_epoch() != *requestor_latest_lease_epoch) {
    return STATUS_FORMAT(
        InvalidArgument,
        "Requestor has a lease epoch of $0 but the latest valid lease epoch for this tserver is $1",
        req.lease_epoch(), requestor_latest_lease_epoch);
  }
  return Status::OK();
}

constexpr auto kTserverRpcsTimeoutDefaultSecs = 60s;
constexpr auto kTserverRpcsBufferForTimeoutDetection = 5s;

template <typename T>
  requires std::disjunction_v<
               std::is_same<T, AcquireObjectLockRequestPB>,
               std::is_same<T, ReleaseObjectLockRequestPB>,
               std::is_same<T, WaitForLockersMultipleRequestPB>>
constexpr bool kIsReleaseRequest = false;

template <>
constexpr bool kIsReleaseRequest<ReleaseObjectLockRequestPB> = true;

void AddLeaseEpochFloor(
    const std::string& uuid, const SysObjectLockEntryPB::LeaseInfoPB& lease_info,
    google::protobuf::RepeatedPtrField<tserver::LeaseEpochFloorPB>& floors) {
  if (!lease_info.has_lease_epoch()) {
    return;
  }
  auto ignore_lease_epochs_before = lease_info.lease_epoch();
  if (!lease_info.live_lease() &&
      ignore_lease_epochs_before != std::numeric_limits<uint64_t>::max()) {
    ++ignore_lease_epochs_before;
  }
  if (ignore_lease_epochs_before == 0) {
    return;
  }
  auto* floor = floors.Add();
  floor->set_session_host_uuid(uuid);
  floor->set_ignore_lease_epochs_before(ignore_lease_epochs_before);
}

// Lease state of a tserver that a fanout was launched to.
struct LiveLeaseSnapshotEntry {
  std::shared_ptr<ObjectLockInfo> object_lock_info;
  uint64_t lease_epoch;
};

// Tservers that have not acked a release, with the lease epoch the failed attempt was sent under.
using UnackedTServers = std::unordered_map<TabletServerId, uint64_t>;

bool IsReleaseAll(const ReleaseObjectLockRequestPB& req) {
  return !req.subtxn_id() && req.object_locks_size() == 0;
}

// Releases of locks held by expired lease epochs need no released-txn record and must not wait for
// in-flight acquires: the lease check rejects every acquire from those epochs.
bool IsLeaseExpiryRelease(const ReleaseObjectLockRequestPB& req) {
  return req.has_ignore_lease_epochs_before();
}

// A release after which the master rejects further acquires for the transaction, and which waits
// for the transaction's in-flight acquires to finish before it is applied.
bool IsTxnFinalRelease(const ReleaseObjectLockRequestPB& req) {
  return IsReleaseAll(req) && !IsLeaseExpiryRelease(req);
}

Status TxnAlreadyReleasedStatus(const TransactionId& txn_id) {
  return STATUS_FORMAT(
      Expired, "Object locks of transaction $0 were already released, rejecting the acquire",
      txn_id);
}

// How long to reject acquires for a txn after a release that doesn't carry the txn's latest
// acquire deadline. A global acquire's deadline is at most the session host's default rpc timeout
// (YsqlClientReadWriteTimeoutMs plus pggate's pg_client_extra_timeout_ms), so this uses the
// master's value of the same flags plus a buffer that covers the extra timeout. A session whose
// lock_timeout exceeds the default, with no lower statement_timeout, sends longer deadlines; for
// such a txn, an acquire arriving after the record is dropped isn't rejected.
MonoDelta FallbackRejectAcquiresDuration() {
  constexpr auto kAcquireDeadlineBuffer = 60s;
  return std::max(
      MonoDelta::FromSeconds(FLAGS_ysql_ddl_max_object_lock_deadline_secs),
      MonoDelta::FromMilliseconds(client::YsqlClientReadWriteTimeoutMs()) +
          MonoDelta(kAcquireDeadlineBuffer));
}

}  // namespace

class ObjectLockInfoManager::Impl {
 public:
  Impl(Master& master, CatalogManager& catalog_manager)
      : master_(master),
        catalog_manager_(catalog_manager),
        clock_(master.clock()),
        poller_(std::bind(&Impl::SchedulePoll, this)) {
    CHECK_OK(ThreadPoolBuilder("object_lock_info_manager").Build(&lock_manager_thread_pool_));
    local_lock_manager_ = std::make_shared<tserver::TSLocalLockManager>(
        clock_, master_.tablet_server(), master_, lock_manager_thread_pool_.get(),
        master_.metric_entity());
  }

  void Start() {
    poller_.Start(
        &catalog_manager_.Scheduler(),
        MonoDelta::FromMilliseconds(FLAGS_object_lock_cleanup_interval_ms));
    auto waiting_txn_registry = std::make_unique<docdb::LocalWaitingTxnRegistry>(
        master_.client_future(), clock_, master_.permanent_uuid(), lock_manager_thread_pool_.get());
    waiting_txn_registry_poller_ = std::make_unique<rpc::Poller>(
        master_.permanent_uuid(), std::bind(&docdb::LocalWaitingTxnRegistry::SendWaitForGraph,
        waiting_txn_registry.get()));
    {
      // Races with Clear() during sys catalog load; each lock manager must be started exactly once.
      LockGuard lock(mutex_);
      waiting_txn_registry_ = std::move(waiting_txn_registry);
      object_lock_infos_map_.clear();
      if (local_lock_manager_) {
        local_lock_manager_->Start(waiting_txn_registry_.get());
      }
    }
    waiting_txn_registry_poller_->Start(
        &master_.messenger()->scheduler(), FLAGS_send_wait_for_report_interval_ms * 1ms);
  }

  void Shutdown() {
    poller_.Shutdown();
    tserver::TSLocalLockManager* lock_manager = nullptr;
    {
      LockGuard lock(mutex_);
      object_lock_infos_map_.clear();
      if (local_lock_manager_) {
        lock_manager = local_lock_manager_.get();
      }
    }
    if (lock_manager) {
      lock_manager->Shutdown();
    }
    if (waiting_txn_registry_poller_) {
      waiting_txn_registry_poller_->Shutdown();
      waiting_txn_registry_poller_.reset();
    }
    std::unique_ptr<docdb::LocalWaitingTxnRegistry> waiting_txn_registry;
    {
      LockGuard lock(mutex_);
      waiting_txn_registry = std::move(waiting_txn_registry_);
    }
    if (waiting_txn_registry) {
      waiting_txn_registry->StartShutdown();
      waiting_txn_registry->CompleteShutdown();
    }
  }

  void LockObject(
      AcquireObjectLockRequestPB&& req, CoarseTimePoint deadline, StdStatusCallback&& callback);

  // A release that carries no catalog versions would let tservers unlock before invalidating
  // their caches, so an error here defers the release instead of sending it without them.
  Status PopulateDbCatalogVersionCache(ReleaseObjectLockRequestPB& req);
  Status UnlockObject(
      ReleaseObjectLockRequestPB&& req, std::optional<StdStatusCallback>&& callback = std::nullopt,
      std::optional<LeaderEpoch> leader_epoch = std::nullopt,
      std::optional<CoarseTimePoint> deadline = std::nullopt);
  Status UnlockObjectSync(
      const ReleaseObjectLocksGlobalRequestPB& master_request,
      tserver::ReleaseObjectLockRequestPB&& tserver_request, CoarseTimePoint deadline);
  void UnlockObject(const TransactionId& txn_id);
  void WaitForLockersMultipleGlobal(
      WaitForLockersMultipleRequestPB&& req, CoarseTimePoint deadline,
      StdStatusCallback&& callback);
  Status MaybePopulateHostInfo(ReleaseObjectLockRequestPB& req) EXCLUDES(mutex_);
  Status PopulateHostInfo(const TransactionId& txn_id, ReleaseObjectLockRequestPB& req)
      EXCLUDES(mutex_);

  Status RefreshYsqlLease(const RefreshYsqlLeaseRequestPB& req,
                          RefreshYsqlLeaseResponsePB& resp,
                          rpc::RpcContext& rpc,
                          const LeaderEpoch& epoch);

  Status RelinquishYsqlLease(const RelinquishYsqlLeaseRequestPB& req,
                             RelinquishYsqlLeaseResponsePB& resp,
                             rpc::RpcContext& rpc,
                             const LeaderEpoch& epoch);

  std::shared_ptr<CountDownLatch> ReleaseLocksHeldByExpiredLeaseEpoch(
      const std::string& tserver_uuid, uint64 max_lease_epoch_to_release,
      std::optional<LeaderEpoch> leader_epoch);

  // Reads each tserver's lease state once, so that the floors, the returned live tservers and
  // live_leases (if not null) reflect the same view. Fails if the requestor's lease epoch is no
  // longer live, since the floors would make every tserver reject the request.
  Result<TSDescriptorVector> PopulateLeaseEpochFloorsAndGetLiveTServers(
      tserver::AcquireObjectLockRequestPB& req,
      std::vector<LiveLeaseSnapshotEntry>* live_leases) const EXCLUDES(mutex_);
  void PopulateLeaseEpochFloorsUnlocked(
      google::protobuf::RepeatedPtrField<tserver::LeaseEpochFloorPB>& floors) const
      REQUIRES(mutex_);

  std::unordered_map<std::string, TServerLeaseInfo> GetLeaseInfos() const EXCLUDES(mutex_);

  void BootstrapLocksPostLoad();

  Status PersistRequest(
      LeaderEpoch epoch, const AcquireObjectLockRequestPB& req, const TransactionId& txn_id)
      EXCLUDES(mutex_);
  Status PersistRequest(
      LeaderEpoch epoch, const ReleaseObjectLockRequestPB& req, const TransactionId& txn_id)
      EXCLUDES(mutex_);
  Status AddToInProgress(LeaderEpoch epoch, const ReleaseObjectLockRequestPB& req) EXCLUDES(mutex_);

  tserver::DdlLockEntriesPB ExportObjectLockInfoForMaster() EXCLUDES(mutex_);
  tserver::DdlLockEntriesPB ExportObjectLockInfoForTServer() EXCLUDES(mutex_);
  tserver::DdlLockEntriesPB ExportObjectLockInfoUnlocked(
      bool include_in_progress_releases) REQUIRES(mutex_);

  void UpdateObjectLocks(const std::string& tserver_uuid, std::shared_ptr<ObjectLockInfo> info)
      EXCLUDES(mutex_);
  void RelaunchInProgressRequests(const LeaderEpoch& leader_epoch, const std::string& tserver_uuid);
  void Clear() EXCLUDES(mutex_);

  const server::ClockPtr& clock() const {
    return clock_;
  }

  std::shared_ptr<ObjectLockInfo> GetOrCreateObjectLockInfo(const std::string& ts_uuid)
      EXCLUDES(mutex_);

  uint64_t next_request_id() {
    return next_request_id_.fetch_add(1);
  }

  bool TabletServerHasLiveLease(const std::string& ts_uuid) const EXCLUDES(mutex_);
  // Unset if the tserver has no live lease.
  std::optional<MonoTime> LiveLeaseDeadline(const std::string& ts_uuid) const EXCLUDES(mutex_);

  void RecordReleaseOutcome(
      const TabletServerId& ts_uuid, uint64_t request_id, const Status& status) EXCLUDES(mutex_);
  void ReleaseTaskFinished(uint64_t request_id) EXCLUDES(mutex_);

  void SetUnackedReleaseTServers(uint64_t request_id, std::optional<UnackedTServers> tservers)
      EXCLUDES(mutex_);
  std::optional<UnackedTServers> GetUnackedReleaseTServers(uint64_t request_id) EXCLUDES(mutex_);

  // Returns false if the transaction's locks were released, in which case the acquire must be
  // rejected. Otherwise counts the acquire in flight until FinishAcquire. Checking for the release
  // and counting under mutex_ makes this atomic w.r.t. a release, which persists its released-txn
  // record before reading the in-flight count under mutex_: either the acquire sees the record, or
  // the release sees the acquire in flight and waits for it.
  bool StartAcquireIfNotReleased(const std::string& session_host_uuid, const TransactionId& txn_id)
      EXCLUDES(mutex_);
  void FinishAcquire(const TransactionId& txn_id) EXCLUDES(mutex_);
  bool IsTxnReleased(const std::string& session_host_uuid, const TransactionId& txn_id)
      EXCLUDES(mutex_);
  bool HasInFlightAcquires(const TransactionId& txn_id) EXCLUDES(mutex_);
  // Whether lease_epoch is the session host's current lease epoch and the lease is live.
  bool IsLeaseEpochLive(const std::string& session_host_uuid, uint64_t lease_epoch)
      EXCLUDES(mutex_);

  void UpdateTxnHostSessionMap(
      const TransactionId& txn_id, const std::string& host_session_uuid, uint64_t lease_epoch)
      EXCLUDES(mutex_);
  void RemoveTxnFromHostSessionMap(const TransactionId& txn_id) EXCLUDES(mutex_);

  std::shared_ptr<tserver::TSLocalLockManager> TEST_ts_local_lock_manager() EXCLUDES(mutex_) {
    // No need to acquire the leader lock for testing.
    LockGuard lock(mutex_);
    return local_lock_manager_;
  }

  Result<SysObjectLockEntryPB> TEST_GetObjectLockInfoPB(const std::string& tserver_uuid)
      EXCLUDES(mutex_) {
    LockGuard lock(mutex_);
    auto it = object_lock_infos_map_.find(tserver_uuid);
    if (it == object_lock_infos_map_.end()) {
      return STATUS_FORMAT(NotFound, "No ObjectLockInfo for tserver $0", tserver_uuid);
    }
    return it->second->LockForRead()->pb;
  }

  tserver::DdlLockEntriesPB TEST_ExportObjectLockInfoForMaster() EXCLUDES(mutex_) {
    return ExportObjectLockInfoForMaster();
  }

  /*
  The local lock manager is used to acquire and release locks on the master itself.

  We will need to recreate the state of the ts_local_lock_manager on the master
  when the master assumes leadership. This will be done by clearing the TSLocalManager and
  replaying the DDL lock requests
  */
  tserver::TSLocalLockManagerPtr ts_local_lock_manager() EXCLUDES(mutex_) {
    catalog_manager_.AssertLeaderLockAcquiredForReading();
    LockGuard lock(mutex_);
    return local_lock_manager_;
  }

  // With live_leases, also records each returned tserver's lease epoch from the same read.
  TSDescriptorVector GetAllTSDescriptorsWithALiveLease(
      std::vector<LiveLeaseSnapshotEntry>* live_leases = nullptr) const;

  std::optional<uint64_t> GetLeaseEpoch(const std::string& ts_uuid) EXCLUDES(mutex_);

 private:
  std::shared_ptr<tserver::TSLocalLockManager> ts_local_lock_manager_during_catalog_loading()
      EXCLUDES(mutex_) {
    catalog_manager_.AssertLeaderLockAcquiredForWriting();
    LockGuard lock(mutex_);
    return local_lock_manager_;
  }

  // Called by the poller on the messenger's scheduler thread; only submits Poll to the catalog
  // manager's background pool.
  void SchedulePoll();
  // Runs on the catalog manager's background pool, one at a time (see poll_running_).
  void Poll() EXCLUDES(mutex_);

  // Marks leases as expired and cleans up locks held by expired lease epochs. Must only be called
  // from Poll, since it accesses expired_lease_epoch_cleanup_tasks_ without synchronization.
  void CleanupExpiredLeaseEpochs(const LeaderEpoch& leader_epoch) EXCLUDES(mutex_);

  // Relaunches persisted release requests that have no task in flight, i.e. whose last attempt
  // failed.
  void RetryFailedReleases(const LeaderEpoch& leader_epoch) EXCLUDES(mutex_);

  // Starts the lease hold-off of fenced tservers whose lease is no longer live.
  void StartLeaseHoldOffs() EXCLUDES(mutex_);

  // Drops released-txn records that no acquire can get past anymore: those past their
  // reject_acquires_until_ht, and those from an older lease epoch of the session host.
  void CleanupReleasedTxns(const LeaderEpoch& leader_epoch) EXCLUDES(mutex_);

  bool IsTxnReleasedUnlocked(const std::string& session_host_uuid, const std::string& txn_id_str)
      REQUIRES(mutex_);

  Status CheckLeaseFence(const TabletServerId& ts_uuid, int64_t instance_seqno)
      EXCLUDES(mutex_);

  Master& master_;
  CatalogManager& catalog_manager_;
  // Used to track in-progress release requests.
  std::atomic<uint64_t> next_request_id_{1};
  const server::ClockPtr clock_;

  using MutexType = std::mutex;
  using LockGuard = std::lock_guard<MutexType>;
  mutable MutexType mutex_;
  std::unordered_map<std::string, std::shared_ptr<ObjectLockInfo>> object_lock_infos_map_
      GUARDED_BY(mutex_);
  struct TxnHostInfo {
    std::string host_session_uuid;
    uint64_t lease_epoch;
  };

  std::unordered_map<TransactionId, TxnHostInfo> txn_host_info_map_ GUARDED_BY(mutex_);
  rpc::Poller poller_;
  std::unique_ptr<ThreadPool> lock_manager_thread_pool_;
  std::shared_ptr<tserver::TSLocalLockManager> local_lock_manager_ GUARDED_BY(mutex_);
  // Unsynchronized: must only be accessed from Poll's call tree. Successive polls run on different
  // threads, and poll_running_ both serializes them and orders their accesses to this map.
  std::unordered_map<TabletServerId, std::shared_ptr<CountDownLatch>>
      expired_lease_epoch_cleanup_tasks_;
  std::unique_ptr<docdb::LocalWaitingTxnRegistry> waiting_txn_registry_ GUARDED_BY(mutex_);
  std::unique_ptr<rpc::Poller> waiting_txn_registry_poller_;

  // Set while a Poll is queued or running, so that a slow Poll is skipped rather than overlapped.
  std::atomic<bool> poll_running_{false};

  // Number of release tasks in flight per request id.
  std::unordered_map<uint64_t, size_t> in_flight_releases_ GUARDED_BY(mutex_);

  // Number of acquires in flight per transaction: from the time the master accepts the acquire
  // until it fails, or until its fanout to the tservers completes. A release of all the
  // transaction's locks waits for these, so that no acquire reaches a tserver after the release.
  // Not cleared on leadership changes, since the acquires of an earlier term still finish.
  std::unordered_map<TransactionId, size_t> in_flight_acquires_ GUARDED_BY(mutex_);

  // Tservers that failed to ack the release with the given request id.
  std::unordered_map<uint64_t, UnackedTServers> unacked_release_tservers_ GUARDED_BY(mutex_);

  struct FailingRelease {
    MonoTime first_failure;
    size_t num_failures = 0;
  };
  struct ReleaseFailures {
    uint64_t lease_epoch = 0;
    std::unordered_map<uint64_t, FailingRelease> by_request_id;
  };
  // Releases that a tserver with a live lease has failed and not yet acked.
  std::unordered_map<TabletServerId, ReleaseFailures> release_failures_ GUARDED_BY(mutex_);

  struct LeaseFence {
    uint64_t lease_epoch;
    // A later instance of the tserver clears the fence: it holds no locks of the fenced instance.
    int64_t instance_seqno;
    // Unset until the master sees the fenced lease expire.
    std::optional<MonoTime> hold_off_until;
  };
  std::unordered_map<TabletServerId, LeaseFence> fenced_tservers_ GUARDED_BY(mutex_);
};

template <class Req>
class UpdateAll {
 public:
  UpdateAll() = default;
  virtual ~UpdateAll() = default;
  virtual const Req& request() const = 0;
  virtual CoarseTimePoint GetClientDeadline() const = 0;
  virtual bool TabletServerHasLiveLease(const std::string& uuid) = 0;
  virtual std::optional<MonoTime> LiveLeaseDeadline(const std::string& uuid) = 0;
  virtual std::optional<uint64_t> GetLeaseEpoch(const std::string& uuid) = 0;
  virtual std::string LogPrefix() const = 0;
  virtual const ash::WaitStateInfoPtr& wait_state() const = 0;
  // Returns an error if the fanout should not retry a tserver anymore.
  virtual Status CheckCanRetry() = 0;
};

template <class Req>
class UpdateAllTServers : public std::enable_shared_from_this<UpdateAllTServers<Req>>,
                          public UpdateAll<Req> {
 public:
  // Used for AcquireObjectLock
  UpdateAllTServers(
      Master& master, CatalogManager& catalog_manager,
      ObjectLockInfoManager::Impl& object_lock_info_manager, Req&& req,
      StdStatusCallback&& callback, CoarseTimePoint deadline,
      std::optional<uint64_t> requestor_latest_lease_epoch, LeaderEpoch epoch,
      TransactionId txn_id);
  // Used for ReleaseObjectLock
  UpdateAllTServers(
      Master& master, CatalogManager& catalog_manager,
      ObjectLockInfoManager::Impl& object_lock_info_manager, Req&& req,
      std::optional<StdStatusCallback>&& callback, LeaderEpoch leader_epoch, TransactionId txn_id,
      CoarseTimePoint deadline);

  Status Launch();
  const Req& request() const override {
    return req_;
  }

  CoarseTimePoint GetClientDeadline() const override {
    return deadline_;
  }

  bool TabletServerHasLiveLease(const std::string& uuid) override {
    return object_lock_info_manager_.TabletServerHasLiveLease(uuid);
  }

  std::optional<MonoTime> LiveLeaseDeadline(const std::string& uuid) override {
    return object_lock_info_manager_.LiveLeaseDeadline(uuid);
  }

  std::optional<uint64_t> GetLeaseEpoch(const std::string& uuid) override {
    return object_lock_info_manager_.GetLeaseEpoch(uuid);
  }

  Trace *trace() const {
    return trace_.get();
  }

  const ash::WaitStateInfoPtr& wait_state() const override {
    return wait_state_;
  }

  // An acquire stops retrying once its transaction's locks were released: the release waits for
  // the fanout, and the transaction has no use for the locks anymore.
  Status CheckCanRetry() override {
    if constexpr (std::is_same_v<Req, AcquireObjectLockRequestPB>) {
      if (object_lock_info_manager_.IsTxnReleased(req_.session_host_uuid(), txn_id_)) {
        return TxnAlreadyReleasedStatus(txn_id_);
      }
    }
    return Status::OK();
  }

  std::string LogPrefix() const override;

 private:
  // Returns false if there were no tservers to launch for.
  Result<bool> LaunchRpcs();
  bool DoLaunchRpcs();
  void Done(size_t i, const Status& s);
  void CheckForDone();
  // Returns true if relaunched.
  Result<bool> RelaunchIfNecessary();
  void DoneAll();
  Status BeforeRpcs();
  Status AfterRpcs();
  void DoCallbackAndRespond(const Status& s);
  Status DoPersistRequestUnlocked(const ScopedLeaderSharedLock& l);
  Status DoPersistRequest();

  std::shared_ptr<RetrySpecificTSRpcTask> TServerTaskFor(
      const TabletServerId& ts_uuid, StdStatusCallback&& callback);

  Master& master_;
  CatalogManager& catalog_manager_;
  ObjectLockInfoManager::Impl& object_lock_info_manager_;
  TSDescriptorVector ts_descriptors_;
  std::atomic<size_t> ts_pending_;
  std::vector<Status> statuses_;
  // Only modified between fanouts, when no UpdateTServer task reads it.
  Req req_;
  // Acquire: lease state of the initial fanout's tservers. An entry is removed once a relaunch was
  // done for its lease change, which bounds the number of relaunches by the initial size.
  // Release: lease state of this fanout's tservers, parallel to ts_descriptors_.
  std::vector<LiveLeaseSnapshotEntry> live_leases_;
  size_t num_relaunches_ = 0;
  const TransactionId txn_id_;
  LeaderEpoch epoch_;
  std::optional<StdStatusCallback> callback_;
  std::optional<uint64_t> requestor_latest_lease_epoch_;
  CoarseTimePoint deadline_;
  const TracePtr trace_;
  const ash::WaitStateInfoPtr wait_state_;
};

template <class Req, class Resp>
class UpdateTServer : public RetrySpecificTSRpcTask {
 public:
  UpdateTServer(
      Master& master, ThreadPool* callback_pool, const TabletServerId& ts_uuid,
      std::shared_ptr<UpdateAll<Req>> shared_all_tservers, StdStatusCallback&& callback);

  server::MonitoredTaskType type() const override { return server::MonitoredTaskType::kObjectLock; }

  std::string type_name() const override { return "Object Lock"; }

  std::string description() const override {
    return Format("$0 $1", type_name(), LogPrefix());
  }

  std::string LogPrefix() const {
    return Format("$0 for TServer: $1 ", shared_all_tservers_->LogPrefix(), permanent_uuid());
  }

 protected:
  void Finished(const Status& status) override;

  Req request() const;

  bool RetryTaskAfterRPCFailure(const Status& status) override;

  MonoTime ComputeDeadline() const override {
    auto computed_deadline = RetrySpecificTSRpcTask::ComputeDeadline();
    computed_deadline.AddDelta(kTserverRpcsBufferForTimeoutDetection);
    return computed_deadline;
  }

 private:
  static constexpr int64_t kMinDelayToLeaseLossMs = 1000;

  TabletId tablet_id() const override { return TabletId(); }

  void HandleResponse(int attempt) override;
  bool SendRequest(int attempt) override;

  // Returns true if this attempt doesn't send an RPC: once the tserver's lease is marked lost (the
  // task completes without it), or while its lease deadline has passed but the lease isn't marked
  // lost yet (the task retries). Either way the rest runs through RpcCallback.
  bool SkipRequestIfLeaseExpired();

  // The lease is checked only when an attempt starts or finishes, never when the cleanup poll marks
  // it lost. Without a cap, the task can sleep through the loss for up to
  // retrying_ts_rpc_max_delay_ms, so wake by the first cleanup poll after the lease deadline.
  int max_delay_ms() override;

  StdStatusCallback callback_;
  Resp resp_;

  std::shared_ptr<UpdateAll<Req>> shared_all_tservers_;

  // Set by SendRequest when it skips an attempt to wait for the lease to be marked lost, so that
  // HandleResponse retries instead of completing the task.
  bool waiting_for_lease_loss_ = false;
};

namespace {

const std::string kNotTheMasterLeader = "Master is not the leader";
const std::string kEpochChanged = "Epoch changed";

Status CheckLeaderLockStatus(const ScopedLeaderSharedLock& l, std::optional<LeaderEpoch> epoch) {
  if (!l.IsInitializedAndIsLeader()) {
    return STATUS(IllegalState, kNotTheMasterLeader);
  }
  if (epoch.has_value() && l.epoch() != *epoch) {
    return STATUS(IllegalState, kEpochChanged);
  }
  return Status::OK();
}

AcquireObjectLockRequestPB TserverRequestFor(
    const AcquireObjectLocksGlobalRequestPB& master_request) {
  AcquireObjectLockRequestPB req;
  req.set_txn_id(master_request.txn_id());
  req.set_subtxn_id(master_request.subtxn_id());
  req.set_session_host_uuid(master_request.session_host_uuid());
  req.mutable_object_locks()->CopyFrom(master_request.object_locks());
  req.set_lease_epoch(master_request.lease_epoch());
  if (master_request.has_ignore_after_hybrid_time()) {
    req.set_ignore_after_hybrid_time(master_request.ignore_after_hybrid_time());
  }
  if (master_request.has_propagated_hybrid_time()) {
    req.set_propagated_hybrid_time(master_request.propagated_hybrid_time());
  }
  req.set_status_tablet(master_request.status_tablet());
  if (master_request.has_background_transaction_id()) {
    req.set_background_transaction_id(master_request.background_transaction_id());
  }
  return req;
}

ReleaseObjectLockRequestPB TserverRequestFor(
    const ReleaseObjectLocksGlobalRequestPB& master_request, size_t request_id) {
  ReleaseObjectLockRequestPB req;
  req.set_txn_id(master_request.txn_id());
  if (master_request.has_subtxn_id()) {
    req.set_subtxn_id(master_request.subtxn_id());
  }
  req.set_session_host_uuid(master_request.session_host_uuid());
  req.set_lease_epoch(master_request.lease_epoch());
  if (master_request.has_apply_after_hybrid_time()) {
    req.set_apply_after_hybrid_time(master_request.apply_after_hybrid_time());
  }
  if (master_request.has_propagated_hybrid_time()) {
    req.set_propagated_hybrid_time(master_request.propagated_hybrid_time());
  }
  req.set_request_id(request_id);
  req.mutable_object_locks()->CopyFrom(master_request.object_locks());
  if (master_request.has_max_acquire_deadline_ht()) {
    req.set_max_acquire_deadline_ht(master_request.max_acquire_deadline_ht());
  }
  return req;
}

WaitForLockersMultipleRequestPB TserverRequestFor(
    const WaitForLockersMultipleGlobalRequestPB& master_request) {
  WaitForLockersMultipleRequestPB req;
  req.set_session_host_uuid(master_request.session_host_uuid());
  req.set_lease_epoch(master_request.lease_epoch());
  req.mutable_object_locks()->CopyFrom(master_request.object_locks());
  if (master_request.has_propagated_hybrid_time()) {
    req.set_propagated_hybrid_time(master_request.propagated_hybrid_time());
  }
  if (master_request.has_background_transaction_id()) {
    req.set_background_transaction_id(master_request.background_transaction_id());
    req.set_background_transaction_status_tablet(
        master_request.background_transaction_status_tablet());
  }
  return req;
}

template <class Resp>
void FillErrorIfRequired(const Status& status, Resp& resp) {
  if (!status.ok()) {
    // An epoch change means a new leadership term began while the request was in flight. Have the
    // client retry against the current leader.
    if (status.IsIllegalState() && (status.message().ToBuffer() == kNotTheMasterLeader ||
                                    status.message().ToBuffer() == kEpochChanged)) {
      resp.mutable_error()->set_code(MasterErrorPB::NOT_THE_LEADER);
    } else {
      resp.mutable_error()->set_code(MasterErrorPB::UNKNOWN_ERROR);
    }
    StatusToPB(status, resp.mutable_error()->mutable_status());
  }
}

std::string ReleaseObjectLockRequestToString(const ReleaseObjectLockRequestPB& pb) {
  std::stringstream ss;
  auto txn_id = FullyDecodeTransactionId(pb.txn_id());
  ss << "ReleaseObjectLockRequestPB{";
  ss << YB_EXPR_TO_STREAM_COMMA_SEPARATED(
      txn_id, pb.subtxn_id(), pb.session_host_uuid(), pb.lease_epoch(),
      pb.apply_after_hybrid_time(), pb.propagated_hybrid_time(), pb.request_id(),
      pb.ignore_lease_epochs_before());
  ss << "}";
  return ss.str();
}

#ifndef NDEBUG

bool CompareReleaseRequestsIgnoringCatalogFields(
    const ReleaseObjectLockRequestPB& req1, const ReleaseObjectLockRequestPB& req2,
    std::string* diff_str = nullptr) {
  // Create a new MessageDifferencer for each call to avoid thread safety issues
  // with static instances
  google::protobuf::util::MessageDifferencer md;

  // Configure fields to ignore
  md.IgnoreField(req1.GetDescriptor()->FindFieldByName("db_catalog_version_data"));
  md.IgnoreField(req1.GetDescriptor()->FindFieldByName("db_catalog_inval_messages_data"));
  md.IgnoreField(req1.GetDescriptor()->FindFieldByName("populate_db_catalog_info"));

  if (diff_str) {
    md.ReportDifferencesToString(diff_str);
  }

  return md.Compare(req1, req2);
}

#endif

// Returns a ReleaseObjectLockRequestPB that is suitable for persisting to the SysCatalog.
// Request_id should have been set by the master when the request is added to the
// in-progress requests map. We do not want to persist db_catalog_* fields here as they
// tend to be large.
// UnlockObject will populate the db_catalog_* fields before constructing UpdateAllTServers.
ReleaseObjectLockRequestPB ReleaseRequestToPersist(const ReleaseObjectLockRequestPB& req) {
  ReleaseObjectLockRequestPB req_to_persist;
  req_to_persist.set_request_id(req.request_id());
  req_to_persist.set_txn_id(req.txn_id());
  if (req.has_subtxn_id()) {
    req_to_persist.set_subtxn_id(req.subtxn_id());
  }
  req_to_persist.set_session_host_uuid(req.session_host_uuid());
  req_to_persist.set_lease_epoch(req.lease_epoch());
  if (req.has_apply_after_hybrid_time()) {
    req_to_persist.set_apply_after_hybrid_time(req.apply_after_hybrid_time());
  }
  if (req.has_propagated_hybrid_time()) {
    req_to_persist.set_propagated_hybrid_time(req.propagated_hybrid_time());
  }
  DCHECK(!req.has_db_catalog_version_data());
  DCHECK(!req.has_db_catalog_inval_messages_data());
  req_to_persist.set_populate_db_catalog_info(req.populate_db_catalog_info());
  req_to_persist.mutable_object_locks()->CopyFrom(req.object_locks());
  if (req.has_ignore_lease_epochs_before()) {
    req_to_persist.set_ignore_lease_epochs_before(req.ignore_lease_epochs_before());
  }
  if (req.has_max_acquire_deadline_ht()) {
    req_to_persist.set_max_acquire_deadline_ht(req.max_acquire_deadline_ht());
  }

#ifndef NDEBUG
  DCHECK(CompareReleaseRequestsIgnoringCatalogFields(req, req_to_persist))
      << "Did we add a new field to the ReleaseObjectLockRequestPB? It should either be ignored or "
         "copied here.";
#endif

  return req_to_persist;
}

template <typename Req>
constexpr const char* ObjectLockOpName() {
  if constexpr (std::is_same_v<Req, ReleaseObjectLockRequestPB>) {
    return "release";
  }
  if constexpr (std::is_same_v<Req, WaitForLockersMultipleRequestPB>) {
    return "wait_for_lockers";
  }
  return "acquire";
}

}  // namespace

ObjectLockInfoManager::ObjectLockInfoManager(Master& master, CatalogManager& catalog_manager)
    : impl_(std::make_unique<ObjectLockInfoManager::Impl>(master, catalog_manager)) {}

ObjectLockInfoManager::~ObjectLockInfoManager() = default;

void ObjectLockInfoManager::Start() {
  impl_->Start();
}

void ObjectLockInfoManager::Shutdown() {
  impl_->Shutdown();
}

void ObjectLockInfoManager::LockObject(
    const AcquireObjectLocksGlobalRequestPB& req, AcquireObjectLocksGlobalResponsePB& resp,
    rpc::RpcContext rpc) {
  // Wrap rpc in a shared_ptr to allow capturing it in a copyable lambda
  auto rpc_ptr = std::make_shared<rpc::RpcContext>(std::move(rpc));
  impl_->LockObject(
      TserverRequestFor(req), rpc_ptr->GetClientDeadline(),
      [&resp, clock = impl_->clock(), rpc_ptr](const Status& s) mutable {
        resp.set_propagated_hybrid_time(clock->Now().ToUint64());
        FillErrorIfRequired(s, resp);
        rpc_ptr->RespondSuccess();
      });
}

void ObjectLockInfoManager::UnlockObject(
    const ReleaseObjectLocksGlobalRequestPB& req, ReleaseObjectLocksGlobalResponsePB& resp,
    rpc::RpcContext rpc) {
  auto request_id = impl_->next_request_id();
  auto tserver_req = TserverRequestFor(req, request_id);
  // wait_for_completion is set by yb-admin and by pg sessions finishing a txn with exclusive locks.
  auto s =
      (req.wait_for_completion()
           ? impl_->UnlockObjectSync(req, std::move(tserver_req), rpc.GetClientDeadline())
           : impl_->UnlockObject(std::move(tserver_req)));
  WARN_NOT_OK(s, "Failed to unlock object");
  resp.set_propagated_hybrid_time(impl_->clock()->Now().ToUint64());
  FillErrorIfRequired(s, resp);
  rpc.RespondSuccess();
}

void ObjectLockInfoManager::WaitForLockersMultipleGlobal(
    const WaitForLockersMultipleGlobalRequestPB& req,
    WaitForLockersMultipleGlobalResponsePB& resp,
    rpc::RpcContext rpc) {
  auto rpc_ptr = std::make_shared<rpc::RpcContext>(std::move(rpc));
  impl_->WaitForLockersMultipleGlobal(
      TserverRequestFor(req), rpc_ptr->GetClientDeadline(),
      [&resp, clock = impl_->clock(), rpc_ptr](const Status& s) mutable {
        resp.set_propagated_hybrid_time(clock->Now().ToUint64());
        FillErrorIfRequired(s, resp);
        rpc_ptr->RespondSuccess();
      });
}

void ObjectLockInfoManager::ReleaseLocksForTxn(const TransactionId& txn_id) {
  impl_->UnlockObject(txn_id);
}

Status ObjectLockInfoManager::RefreshYsqlLease(
    const RefreshYsqlLeaseRequestPB& req, RefreshYsqlLeaseResponsePB& resp, rpc::RpcContext& rpc,
    const LeaderEpoch& epoch) {
  return impl_->RefreshYsqlLease(req, resp, rpc, epoch);
}

Status ObjectLockInfoManager::RelinquishYsqlLease(
    const RelinquishYsqlLeaseRequestPB& req, RelinquishYsqlLeaseResponsePB& resp,
    rpc::RpcContext& rpc, const LeaderEpoch& epoch) {
  return impl_->RelinquishYsqlLease(req, resp, rpc, epoch);
}

std::shared_ptr<CountDownLatch> ObjectLockInfoManager::ReleaseLocksHeldByExpiredLeaseEpoch(
    const std::string& tserver_uuid, uint64 max_lease_epoch_to_release,
    std::optional<LeaderEpoch> leader_epoch) {
  return impl_->ReleaseLocksHeldByExpiredLeaseEpoch(
      tserver_uuid, max_lease_epoch_to_release, leader_epoch);
}

std::unordered_map<std::string, TServerLeaseInfo>
ObjectLockInfoManager::GetLeaseInfos() const {
  return impl_->GetLeaseInfos();
}

void ObjectLockInfoManager::BootstrapLocksPostLoad() {
  impl_->BootstrapLocksPostLoad();
}

void ObjectLockInfoManager::UpdateObjectLocks(
    const std::string& tserver_uuid, std::shared_ptr<ObjectLockInfo> info) {
  impl_->UpdateObjectLocks(tserver_uuid, info);
}

void ObjectLockInfoManager::RelaunchInProgressRequests(
    const LeaderEpoch& leader_epoch, const std::string& tserver_uuid) {
  impl_->RelaunchInProgressRequests(leader_epoch, tserver_uuid);
}

void ObjectLockInfoManager::Clear() { impl_->Clear(); }

std::shared_ptr<tserver::TSLocalLockManager> ObjectLockInfoManager::ts_local_lock_manager() {
  return impl_->ts_local_lock_manager();
}

TSDescriptorVector ObjectLockInfoManager::GetAllTSDescriptorsWithALiveLease() const {
  return impl_->GetAllTSDescriptorsWithALiveLease();
}

bool ObjectLockInfoManager::TabletServerHasLiveLease(const std::string& ts_uuid) const {
  return impl_->TabletServerHasLiveLease(ts_uuid);
}

std::shared_ptr<tserver::TSLocalLockManager> ObjectLockInfoManager::TEST_ts_local_lock_manager() {
  return impl_->TEST_ts_local_lock_manager();
}

Result<SysObjectLockEntryPB> ObjectLockInfoManager::TEST_GetObjectLockInfoPB(
    const std::string& tserver_uuid) {
  return impl_->TEST_GetObjectLockInfoPB(tserver_uuid);
}

tserver::DdlLockEntriesPB ObjectLockInfoManager::TEST_ExportObjectLockInfoForMaster() {
  return impl_->TEST_ExportObjectLockInfoForMaster();
}

std::shared_ptr<ObjectLockInfo> ObjectLockInfoManager::Impl::GetOrCreateObjectLockInfo(
    const std::string& ts_uuid) {
  LockGuard lock(mutex_);
  auto it = object_lock_infos_map_.find(ts_uuid);
  if (it != object_lock_infos_map_.end()) {
    return it->second;
  } else {
    std::shared_ptr<ObjectLockInfo> info = std::make_shared<ObjectLockInfo>(ts_uuid);
    object_lock_infos_map_.insert({ts_uuid, info});
    return info;
  }
}

bool ObjectLockInfoManager::Impl::TabletServerHasLiveLease(const std::string& ts_uuid) const {
  return LiveLeaseDeadline(ts_uuid).has_value();
}

std::optional<MonoTime> ObjectLockInfoManager::Impl::LiveLeaseDeadline(
    const std::string& ts_uuid) const {
  LockGuard lock(mutex_);
  auto it = object_lock_infos_map_.find(ts_uuid);
  if (it == object_lock_infos_map_.end() ||
      !it->second->LockForRead()->pb.lease_info().live_lease()) {
    return std::nullopt;
  }
  return it->second->ysql_lease_deadline();
}

void ObjectLockInfoManager::Impl::UpdateTxnHostSessionMap(
    const TransactionId& txn_id, const std::string& host_session_uuid, uint64_t lease_epoch) {
  LockGuard lock(mutex_);
  txn_host_info_map_[txn_id] = TxnHostInfo{host_session_uuid, lease_epoch};
}

void ObjectLockInfoManager::Impl::RemoveTxnFromHostSessionMap(const TransactionId& txn_id) {
  LockGuard lock(mutex_);
  txn_host_info_map_.erase(txn_id);
}

TSDescriptorVector ObjectLockInfoManager::Impl::GetAllTSDescriptorsWithALiveLease(
    std::vector<LiveLeaseSnapshotEntry>* live_leases) const {
  auto all_descriptors = master_.ts_manager()->GetAllDescriptors();
  if (live_leases) {
    live_leases->clear();
  }
  TSDescriptorVector descriptors;
  LockGuard lock(mutex_);
  for (auto& desc : all_descriptors) {
    auto it = object_lock_infos_map_.find(desc->id());
    if (it == object_lock_infos_map_.end()) {
      continue;
    }
    auto l = it->second->LockForRead();
    const auto& lease_info = l->pb.lease_info();
    if (!lease_info.live_lease()) {
      continue;
    }
    if (live_leases) {
      live_leases->push_back(LiveLeaseSnapshotEntry{
          .object_lock_info = it->second,
          .lease_epoch = lease_info.lease_epoch(),
      });
    }
    descriptors.push_back(std::move(desc));
  }
  return descriptors;
}

Status ObjectLockInfoManager::Impl::PersistRequest(
    LeaderEpoch epoch, const AcquireObjectLockRequestPB& req, const TransactionId& txn_id) {
  TRACE_FUNC();
  const auto& session_host_uuid = req.session_host_uuid();
  const auto lease_epoch = req.lease_epoch();
  UpdateTxnHostSessionMap(txn_id, session_host_uuid, lease_epoch);
  std::shared_ptr<ObjectLockInfo> object_lock_info = GetOrCreateObjectLockInfo(session_host_uuid);
  auto lock = object_lock_info->LockForWrite();
  auto& txns_map = (*lock.mutable_data()->pb.mutable_lease_epochs())[lease_epoch];
  auto& subtxns_map = (*txns_map.mutable_transactions())[txn_id.ToString()];
  subtxns_map.set_status_tablet(req.status_tablet());
  if (req.has_background_transaction_id()) {
    subtxns_map.set_background_transaction_id(req.background_transaction_id());
  }
  auto& object_locks_list = (*subtxns_map.mutable_subtxns())[req.subtxn_id()];
  object_locks_list.mutable_locks()->MergeFrom(req.object_locks());
  RETURN_NOT_OK(catalog_manager_.sys_catalog()->Upsert(epoch, object_lock_info));
  lock.Commit();
  return Status::OK();
}

Status ObjectLockInfoManager::Impl::AddToInProgress(
    LeaderEpoch epoch, const ReleaseObjectLockRequestPB& req) {
  TRACE_FUNC();
  VLOG(3) << __PRETTY_FUNCTION__ << ReleaseObjectLockRequestToString(req);
  const auto& session_host_uuid = req.session_host_uuid();
  std::shared_ptr<ObjectLockInfo> object_lock_info = GetOrCreateObjectLockInfo(session_host_uuid);
  DCHECK(req.has_request_id()) << "Request id not set for release request: "
                               << req.ShortDebugString();
  auto lock = object_lock_info->LockForWrite();
  bool modified = false;
  auto iter = lock->pb.in_progress_release_request().find(req.request_id());
  const bool is_new_request = iter == lock->pb.in_progress_release_request().end();
  if (!is_new_request) {
    const auto& existing_req = iter->second;
    VLOG(0) << "Request already found among persisted in progress requests: "
            << ReleaseObjectLockRequestToString(existing_req);

#ifndef NDEBUG
    std::string diff_str;
    bool are_equal = CompareReleaseRequestsIgnoringCatalogFields(req, existing_req, &diff_str);
    LOG_IF(DFATAL, !are_equal) << "Failed to match "
                               << ReleaseObjectLockRequestToString(existing_req) << " with "
                               << ReleaseObjectLockRequestToString(req) << "\n difference: \n"
                               << diff_str;
#endif
  } else {
    (*lock.mutable_data()->pb.mutable_in_progress_release_request())[req.request_id()] =
        ReleaseRequestToPersist(req);
    modified = true;
  }
  // Persisted with the release in one write, and before the release reads the in-flight acquires.
  // See StartAcquireIfNotReleased.
  if (IsTxnFinalRelease(req)) {
    const auto txn_id_str = VERIFY_RESULT(FullyDecodeTransactionId(req.txn_id())).ToString();
    const auto reject_until = req.has_max_acquire_deadline_ht()
        ? HybridTime(req.max_acquire_deadline_ht())
        : clock_->Now().AddDelta(FallbackRejectAcquiresDuration());
    auto& released_txns = *lock.mutable_data()->pb.mutable_released_txns();
    auto it = released_txns.find(txn_id_str);
    // No record past its deadline, where acquires for the txn are rejected by their
    // ignore_after_hybrid_time. No record once the txn's lease epoch is no longer live either:
    // UnlockObject doesn't defer such a release, so an acquire rejected after its local grant would
    // leave that grant behind. Without a record, the acquire is persisted, its fanout fails on the
    // requestor's lease, and the lease expiry cleanup releases it.
    const auto& lease_info = lock->pb.lease_info();
    const bool skip_record =
        reject_until < clock_->Now() ||
        !(lease_info.live_lease() && lease_info.lease_epoch() == req.lease_epoch());
    // Only the first launch of a request writes the record, and an existing record is never
    // extended: no acquire of the txn starts after the first record, so no later release can need a
    // later deadline. A relaunch would otherwise rewrite it on every poll while the release is
    // deferred, and move a fallback record's window.
    if (!skip_record && is_new_request && it == released_txns.end()) {
      auto& record = released_txns[txn_id_str];
      record.set_reject_acquires_until_ht(reject_until.ToUint64());
      record.set_lease_epoch(req.lease_epoch());
      modified = true;
    }
  }
  if (!modified) {
    return Status::OK();
  }
  RETURN_NOT_OK(catalog_manager_.sys_catalog()->Upsert(epoch, object_lock_info));
  lock.Commit();
  return Status::OK();
}

Status ObjectLockInfoManager::Impl::PersistRequest(
    LeaderEpoch epoch, const ReleaseObjectLockRequestPB& req, const TransactionId& txn_id) {
  TRACE_FUNC();
  VLOG(3) << __PRETTY_FUNCTION__ << ReleaseObjectLockRequestToString(req);
  const auto& session_host_uuid = req.session_host_uuid();
  const auto lease_epoch = req.lease_epoch();
  const bool erase_txn = IsReleaseAll(req);
  if (erase_txn) {
    RemoveTxnFromHostSessionMap(txn_id);
  }
  std::shared_ptr<ObjectLockInfo> object_lock_info = GetOrCreateObjectLockInfo(session_host_uuid);
  auto lock = object_lock_info->LockForWrite();
  auto& txns_map = (*lock.mutable_data()->pb.mutable_lease_epochs())[lease_epoch];
  if (erase_txn) {
    txns_map.mutable_transactions()->erase(txn_id.ToString());
  } else if (req.subtxn_id() != 0) {
    auto& subtxns_map = (*txns_map.mutable_transactions())[txn_id.ToString()];
    subtxns_map.mutable_subtxns()->erase(req.subtxn_id());
  }
  if (txns_map.transactions().empty()) {
    lock.mutable_data()->pb.mutable_lease_epochs()->erase(lease_epoch);
  }
  lock.mutable_data()->pb.mutable_in_progress_release_request()->erase(req.request_id());
  RETURN_NOT_OK(catalog_manager_.sys_catalog()->Upsert(epoch, object_lock_info));
  lock.Commit();
  return Status::OK();
}

tserver::DdlLockEntriesPB ObjectLockInfoManager::Impl::ExportObjectLockInfoForMaster() {
  LockGuard lock(mutex_);
  // Master reconstructs the state upon failover, and doesn't need to apply in progress releases
  // as they would be re-launched and applied locally when all tservers ack the release.
  return ExportObjectLockInfoUnlocked(true /* include_in_progress_releases */);
}

tserver::DdlLockEntriesPB ObjectLockInfoManager::Impl::ExportObjectLockInfoForTServer() {
  LockGuard lock(mutex_);
  // Ignore in progress releases for tservers being newly granted a ysql lease, since the release
  // was already launched and would eventually go through.
  return ExportObjectLockInfoUnlocked(false /* include_in_progress_releases */);
}

tserver::DdlLockEntriesPB ObjectLockInfoManager::Impl::ExportObjectLockInfoUnlocked(
    bool include_in_progress_releases) REQUIRES(mutex_) {
  VLOG(2) << __PRETTY_FUNCTION__;
  std::unordered_map<TransactionId, std::unordered_set<int>> in_progress_release_txns;
  if (!include_in_progress_releases) {
    for (const auto& [host_uuid, per_host_entry] : object_lock_infos_map_) {
      auto l = per_host_entry->LockForRead();
      for (const auto& [_, release_req] : l->pb.in_progress_release_request()) {
        auto it = in_progress_release_txns.try_emplace(
            CHECK_RESULT(FullyDecodeTransactionId(release_req.txn_id()))).first;
        it->second.insert(release_req.has_subtxn_id() ? release_req.subtxn_id() : 0);
      }
    }
  }

  tserver::DdlLockEntriesPB entries;
  for (const auto& [host_uuid, per_host_entry] : object_lock_infos_map_) {
    auto l = per_host_entry->LockForRead();
    if (!l->pb.lease_info().has_lease_epoch()) {
      continue;
    }
    if (!include_in_progress_releases && !l->pb.lease_info().live_lease()) {
      continue;
    }
    for (const auto& [lease_epoch, txns_map] : l->pb.lease_epochs()) {
      if (!include_in_progress_releases && lease_epoch != l->pb.lease_info().lease_epoch()) {
        continue;
      }
      for (const auto& [txn_id_str, subtxns_map] : txns_map.transactions()) {
        auto txn_id = CHECK_RESULT(TransactionId::FromString(txn_id_str));
        auto it = include_in_progress_releases
            ? in_progress_release_txns.end()
            : in_progress_release_txns.find(txn_id);
        if (it != in_progress_release_txns.end() && it->second.contains(0)) {
          continue;
        }
        for (const auto& [subtxn_id, object_locks_list] : subtxns_map.subtxns()) {
          if (it != in_progress_release_txns.end() && it->second.contains(subtxn_id)) {
            continue;
          }
          auto* lock_entries_pb = entries.add_lock_entries();
          lock_entries_pb->set_session_host_uuid(host_uuid);
          lock_entries_pb->set_txn_id(txn_id.data(), txn_id.size());
          lock_entries_pb->set_status_tablet(subtxns_map.status_tablet());
          lock_entries_pb->set_subtxn_id(subtxn_id);
          lock_entries_pb->mutable_object_locks()->MergeFrom(object_locks_list.locks());
          if (subtxns_map.has_background_transaction_id()) {
            lock_entries_pb->set_background_transaction_id(subtxns_map.background_transaction_id());
          }
        }
      }
    }
  }
  PopulateLeaseEpochFloorsUnlocked(*entries.mutable_lease_epoch_floors());
  VLOG(3) << "Exported " << yb::ToString(entries);
  return entries;
}

/*
  Taking DDL locks at the master involves 2 steps:
  1. Acquire the locks locally - in the master's TSLocalLockManager.
     The TSLocalLockManager should only contain the DDL lock requests. Thus,
     if there is a conflict detected here, the request waits here before
     requesting the locks from the TServers.
  2. Once the locks are locally acquired -- this guarantees that the lock request
     does not conflict with any other DDL lock request already granted or in progress.
     Thus, we update the persisted state in the SysCatalog, to ensure that any
     new TServer joining the cluster will get the latest state of the locks.
  3. We then proceed to request the locks to be taken at all the registered TServers.
      This is done in parallel. If any of the TServers fail to acquire the lock, the
      request will fail. However the locks that were acquired locally will not be released
      or cleaned up as part of this RPC.
      a) The YBClient may choose to retry this, and run the request to completion (since the
      lock requests are idempotent), or it may bubble up the failure to the Pgclient.
      b) PgClient session is expected to release the lock(s) for any request that it has made,
      ** even if the request/rpc fails **, when the session/transaction finishes/aborts.
         This is easily done using the *release_all_locks* flag in the ReleaseObjectLockRequestPB.
      c) If the PgClient/Session itself fails, these locks will be released when the failure
      is detected and the session is cleaned up.


  The same steps are followed for releasing the locks.
   - But what if the release fails due to miscommunication with the TServer? The Async RPC
     framework will retry the RPC until the TServer loses its YSQL lease.
     If the TServer loses its lease, the TSLocalLockManager should clean up its state and
     bootstrap again from the master based on the persisted state in the SysCatalog.

  Amit: What if we are in a wedged state where
    - incoming RPCs from TServer -> Master (Heartbeats, etc) are fine.
     But,
    - the RPCs from Master -> TServer are failing.
    This is a rare case, but can happen.
    Possible solution:
    We could have a mechanism to detect this and ensure that the master does not
    referesh the YSQL lease for such a TServer which is not able to accept RPCs from the master.
    --- this is not implemented -- just brainstorming. TBD.

  Master failover-
    - The new master should be able to recreate the state of the TSLocalLockManager. However, it
    may not launch in-progress rpc's again? Or should it?
    - The RPCs can be retried by the YBClient/PgClient, or left for the release request to clean up.
*/
void ObjectLockInfoManager::Impl::LockObject(
    AcquireObjectLockRequestPB&& req, CoarseTimePoint deadline, StdStatusCallback&& callback) {
  VLOG(1) << __PRETTY_FUNCTION__ << req.ShortDebugString();

  // Do preparation work before creating UpdateAllTServers
  auto requestor_latest_lease_epoch = GetLeaseEpoch(req.session_host_uuid());

  // Decode transaction ID once
  auto txn_id_result = FullyDecodeTransactionId(req.txn_id());
  if (!txn_id_result.ok()) {
    callback(txn_id_result.status());
    return;
  }
  auto txn_id = std::move(*txn_id_result);

  // Validate the request
  auto validation_status = ValidateLockRequest(req, requestor_latest_lease_epoch);
  if (!validation_status.ok()) {
    callback(validation_status);
    return;
  }

  // Get leader lock and local lock manager
  LeaderEpoch epoch;
  std::shared_ptr<tserver::TSLocalLockManager> local_lock_manager;
  {
    SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
    auto leader_status = CheckLeaderLockStatus(l, std::nullopt);
    if (!leader_status.ok()) {
      callback(leader_status);
      return;
    }
    epoch = l.epoch();
    local_lock_manager = ts_local_lock_manager();
  }

  if (!StartAcquireIfNotReleased(req.session_host_uuid(), txn_id)) {
    auto status = TxnAlreadyReleasedStatus(txn_id);
    VLOG(1) << status;
    callback(status);
    return;
  }
  // Ends the acquire's in-flight period exactly once: when it responds, or if the callback is
  // dropped without being run.
  class InFlightAcquire {
   public:
    InFlightAcquire(Impl& impl, const TransactionId& txn_id) : impl_(impl), txn_id_(txn_id) {}
    ~InFlightAcquire() { Finish(); }
    void Finish() {
      if (!finished_.exchange(true)) {
        impl_.FinishAcquire(txn_id_);
      }
    }

   private:
    Impl& impl_;
    const TransactionId txn_id_;
    std::atomic<bool> finished_{false};
  };
  callback = [in_flight = std::make_shared<InFlightAcquire>(*this, txn_id),
              callback = std::move(callback)](const Status& s) {
    in_flight->Finish();
    callback(s);
  };

  // Acquire locks locally first
  auto req_shared = std::make_shared<AcquireObjectLockRequestPB>(std::move(req));
  ASH_ENABLE_CONCURRENT_UPDATES();
  auto wait_state_ptr = ash::WaitStateInfo::CurrentWaitState();
  local_lock_manager->AcquireObjectLocksAsync(
      *req_shared, deadline,
      [req_shared, epoch, requestor_latest_lease_epoch, deadline, txn_id,
       wait_state_ptr, callback = std::move(callback), this](Status s) mutable {
        if (!s.ok()) {
          LOG(WARNING) << "Failed to acquire object locks locally: " << s;
          callback(s);
          return;
        }
        // The transaction's locks were released while this acquire waited locally. Don't fan it
        // out: the release waits for this acquire, and then releases the lock just granted here.
        if (IsTxnReleased(req_shared->session_host_uuid(), txn_id)) {
          auto status = TxnAlreadyReleasedStatus(txn_id);
          VLOG(1) << status;
          callback(status);
          return;
        }

        // If local acquisition succeeded, create and launch UpdateAllTServers
        ADOPT_WAIT_STATE(wait_state_ptr);
        auto lock_objects = std::make_shared<UpdateAllTServers<AcquireObjectLockRequestPB>>(
            master_, catalog_manager_, *this, std::move(*req_shared), std::move(callback),
            std::move(deadline), requestor_latest_lease_epoch, std::move(epoch), std::move(txn_id));
        WARN_NOT_OK(lock_objects->Launch(), "Failed to launch lock objects");
      });
}

Status ObjectLockInfoManager::Impl::PopulateDbCatalogVersionCache(
    ReleaseObjectLockRequestPB& req) {
  if (!req.populate_db_catalog_info()) {
    return Status::OK();
  }
  // Until initdb creates pg_yb_catalog_version there are no catalog caches to invalidate.
  if (!VERIFY_RESULT(catalog_manager_.IsYsqlCatalogVersionTableCreated())) {
    return Status::OK();
  }
  if (PREDICT_FALSE(FLAGS_TEST_fail_populate_db_catalog_info_on_release)) {
    return STATUS(IllegalState, "TEST_fail_populate_db_catalog_info_on_release set");
  }
  // Captured before the read below, and handed to Install() at the end:
  // it is what lets that call notice a leader stepdown that reset the cache in between, and
  // decline rather than repopulating it with pre-stepdown data.
  const auto cache_generation = catalog_manager_.pg_catalog_versions_cache().Generation();

  // TODO: Currently, we fetch and send catalog version of all dbs because the cache invalidation
  // logic on the tserver side expects a full report. Fix it and then optimize the below to only
  // send the catalog version of the db being operated on by the txn.
  DbOidToCatalogVersionMap versions;
  uint64_t fingerprint;
  HybridTime read_ht;
  RETURN_NOT_OK_PREPEND(
      catalog_manager_.GetYsqlAllDBCatalogVersions(
          false /* use_cache */, &versions, &fingerprint, &read_ht),
      "Couldn't read catalog versions for an exclusive lock release");
  if (versions.empty()) {
    return Status::OK();
  }
  auto* db_catalog_version_data = req.mutable_db_catalog_version_data();
  // The catalog version data may become out of date by the time these requests are
  // retried and processed by the TServer.
  db_catalog_version_data->set_ignore_catalog_version_staleness_check(true);
  for (const auto& it : versions) {
    auto* const catalog_version_pb = db_catalog_version_data->add_db_catalog_versions();
    catalog_version_pb->set_db_oid(it.first);
    catalog_version_pb->set_current_version(it.second.current_version);
    catalog_version_pb->set_last_breaking_version(it.second.last_breaking_version);
  }

  // update_messages distinguishes "leave the messages cache alone" (feature off) from "replace
  // it", where a nullopt payload marks the messages unavailable so the next refresh re-reads
  // them. Leaving a valid-but-older messages cache in place while advancing the versions would be
  // worse than either: RefreshPgCatalogVersionCache decides whether to re-read
  // pg_yb_invalidation_messages by comparing fingerprints, so it would conclude nothing changed
  // and never catch the messages up.
  bool update_messages = false;
  std::optional<DbOidVersionToMessageListMap> messages;
  if (FLAGS_ysql_yb_enable_invalidation_messages) {
    update_messages = true;
    auto inval_messages = catalog_manager_.GetYsqlCatalogInvalationMessages(false /* use_cache */);
    if (inval_messages.ok()) {
      messages = std::move(*inval_messages);
    } else {
      LOG(WARNING) << "Couldn't populate invalidation messages in lock release request "
                   << inval_messages.status();
    }
  }

  // Feed the same snapshot into the heartbeat catalog versions cache, before the request above is
  // sent. That cache is refreshed by a periodic task, which can lag a broadcast by up to one
  // period, and longer when its sys catalog read is slow. While it lags, the broadcast would push
  // tservers past any version the heartbeat will ever report -- which the tserver's staleness
  // check treats as divergence and crashes on. Installing here keeps the cache at least as new as
  // anything broadcast, independently of that task's timing.
  //
  // `messages` is passed by value, i.e. copied, because the loop below moves it into the request.
  // Installing after that loop instead would cache empty message lists for real versions, which a
  // tserver merging them against genuine content reports as a message_list mismatch DFATAL.
  catalog_manager_.pg_catalog_versions_cache().Install(
      cache_generation, read_ht, std::move(versions), fingerprint, update_messages, messages);

  if (!messages) {
    // Feature disabled, or the read above failed. Either way there is nothing to send; the
    // version bump alone makes tservers do a full catalog refresh.
    return Status::OK();
  }
  auto* const mutable_messages_data = req.mutable_db_catalog_inval_messages_data();
  for (auto& [db_oid_version, message_list] : *messages) {
    auto* const db_inval_messages = mutable_messages_data->add_db_catalog_inval_messages();
    db_inval_messages->set_db_oid(db_oid_version.first);
    db_inval_messages->set_current_version(db_oid_version.second);
    if (message_list.has_value()) {
      db_inval_messages->set_message_list(std::move(*message_list));
    }
  }
  return Status::OK();
}

Status ObjectLockInfoManager::Impl::UnlockObjectSync(
    const ReleaseObjectLocksGlobalRequestPB& req, ReleaseObjectLockRequestPB&& tserver_req,
    CoarseTimePoint deadline) {
  auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(req.txn_id()));
  // If the txn is scheduled for ddl verification, UnlockObject will be a no-op.
  // Let us first wait to make sure that it is not queued for ddl verification.
  const bool release_all = IsReleaseAll(tserver_req);
  RETURN_NOT_OK(Wait(
      [this, &txn_id, release_all] {
        return !catalog_manager_.DeferObjectLockReleaseToDdlVerifier(txn_id, release_all);
      },
      deadline, "Waiting for DDL verification to finish"));
  const auto request_id = tserver_req.request_id();
  auto promise = std::make_shared<std::promise<Status>>();
  WARN_NOT_OK(
      UnlockObject(
        std::move(tserver_req), [promise](const Status& s) { promise->set_value(s); }),
      "Failed to unlock object");
  auto future = promise->get_future();
  if (future.wait_until(deadline) == std::future_status::ready) {
    return future.get();
  }
  // Pre-persist failures run the callback inline, so a timeout means the request is persisted.
  LOG(INFO) << Format(
      "Release request $0 for txn $1 is persisted but not yet applied by the deadline, the master "
      "will keep retrying it", request_id, txn_id);
  return Status::OK();
}

Status ObjectLockInfoManager::Impl::UnlockObject(
    ReleaseObjectLockRequestPB&& req, std::optional<StdStatusCallback>&& callback,
    std::optional<LeaderEpoch> leader_epoch, std::optional<CoarseTimePoint> deadline) {
  VLOG(1) << __PRETTY_FUNCTION__ << ReleaseObjectLockRequestToString(req);

  // Helper lambda to call callback and return status
  auto callback_and_return = [&callback](const Status& status) -> Status {
    if (callback) {
      (*callback)(status);
    }
    return status;
  };

  if (req.session_host_uuid().empty()) {
    // session_host_uuid would be unset for release requests that are manually
    // initiated through yb-admin.
    auto s = MaybePopulateHostInfo(req);
    if (!s.ok()) {
      return callback_and_return(s);
    }
  }

  // Do preparation work before creating UpdateAllTServers
  auto txn_id_result = FullyDecodeTransactionId(req.txn_id());
  if (!txn_id_result.ok()) {
    return callback_and_return(txn_id_result.status());
  }
  auto txn_id = std::move(*txn_id_result);

  // Check if DDL verification is in progress
  if (catalog_manager_.DeferObjectLockReleaseToDdlVerifier(txn_id, IsReleaseAll(req))) {
    VLOG(1) << "Transaction " << txn_id << " is already scheduled for ddl verification. "
            << "Ignoring release request, as the locks are released once its verification "
            << "state goes away.";
    return callback_and_return(Status::OK());
  }

  VLOG(2) << "Processing release request for transaction " << txn_id << ": "
          << ReleaseObjectLockRequestToString(req);

  // Get leader lock and epoch if not provided
  LeaderEpoch epoch;
  if (leader_epoch.has_value()) {
    epoch = *leader_epoch;
  } else {
    SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
    auto leader_status = CheckLeaderLockStatus(l, std::nullopt);
    if (!leader_status.ok()) {
      return callback_and_return(leader_status);
    }
    epoch = l.epoch();
  }

  const auto request_id = req.request_id();
  {
    LockGuard lock(mutex_);
    ++in_flight_releases_[request_id];
  }
  CancelableScopeExit finished_guard{[this, request_id] { ReleaseTaskFinished(request_id); }};

  // Add to in-progress requests before launching RPCs
  auto add_status = AddToInProgress(epoch, req);
  if (!add_status.ok()) {
    return callback_and_return(add_status);
  }

  // Do this check after adding the request to in progress requests.
  if (PREDICT_FALSE(FLAGS_TEST_skip_launch_release_request)) {
    return callback_and_return(Status::OK());
  }

  // An acquire of the transaction that is still in flight could reach a tserver after the release.
  // The release is persisted, so RetryFailedReleases relaunches it once the acquires finish. The
  // poll interval also gives a tserver time to finish an acquire rpc that the master stopped
  // waiting for. No new acquire can start, since the released-txn record is persisted by now.
  // Once the session host's lease epoch is no longer live, the lease check fences the acquires
  // instead, and the release must not wait: the lease expiry cleanup leaves the txn to it.
  if (IsTxnFinalRelease(req) && HasInFlightAcquires(txn_id) &&
      IsLeaseEpochLive(req.session_host_uuid(), req.lease_epoch())) {
    VLOG(1) << "Deferring release request " << req.request_id() << " for txn " << txn_id
            << " until its in-flight acquires finish";
    DEBUG_ONLY_TEST_SYNC_POINT_CALLBACK(
        "ObjectLockInfoManager::Impl::UnlockObject:DeferredForInFlightAcquires", &txn_id);
    return callback_and_return(Status::OK());
  }

  // The request stays persisted as in progress, so RetryFailedReleases relaunches it. No tserver
  // was contacted, so this counts no failures toward a fence.
  if (auto s = PopulateDbCatalogVersionCache(req); !s.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 10) << "Deferring release request " << req.request_id()
                                     << " for txn " << txn_id << ": " << s;
    return callback_and_return(Status::OK());
  }

  // The task calls ReleaseTaskFinished once it completes.
  finished_guard.Cancel();
  auto task_deadline = deadline.value_or(CoarseMonoClock::Now() + kTserverRpcsTimeoutDefaultSecs);
  auto unlock_objects = std::make_shared<UpdateAllTServers<ReleaseObjectLockRequestPB>>(
      master_, catalog_manager_, *this, std::move(req), std::move(callback), std::move(epoch),
      std::move(txn_id), task_deadline);
  return unlock_objects->Launch();
}

Status ObjectLockInfoManager::Impl::MaybePopulateHostInfo(ReleaseObjectLockRequestPB& req) {
  auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(req.txn_id()));
  auto res = PopulateHostInfo(txn_id, req);
  if (!res.ok() && PREDICT_FALSE(FLAGS_TEST_allow_unknown_txn_release_request)) {
    LOG(INFO) << "Release is request for an unknown txn " << txn_id.ToString()
              << ". But, we will still proceed";
    return Status::OK();
  }
  return res;
}

Status ObjectLockInfoManager::Impl::PopulateHostInfo(
    const TransactionId& txn_id, ReleaseObjectLockRequestPB& req) {
  LockGuard lock(mutex_);
  auto it = txn_host_info_map_.find(txn_id);
  if (it == txn_host_info_map_.end()) {
    return STATUS(NotFound, "Transaction not found in host session map");
  }
  auto& txn_host_info = it->second;
  req.set_session_host_uuid(txn_host_info.host_session_uuid);
  req.set_lease_epoch(txn_host_info.lease_epoch);
  return Status::OK();
}

bool ObjectLockInfoManager::Impl::IsTxnReleasedUnlocked(
    const std::string& session_host_uuid, const std::string& txn_id_str) {
  auto it = object_lock_infos_map_.find(session_host_uuid);
  if (it == object_lock_infos_map_.end()) {
    return false;
  }
  return it->second->LockForRead()->pb.released_txns().contains(txn_id_str);
}

bool ObjectLockInfoManager::Impl::IsTxnReleased(
    const std::string& session_host_uuid, const TransactionId& txn_id) {
  const auto txn_id_str = txn_id.ToString();
  LockGuard lock(mutex_);
  return IsTxnReleasedUnlocked(session_host_uuid, txn_id_str);
}

bool ObjectLockInfoManager::Impl::StartAcquireIfNotReleased(
    const std::string& session_host_uuid, const TransactionId& txn_id) {
  const auto txn_id_str = txn_id.ToString();
  LockGuard lock(mutex_);
  if (IsTxnReleasedUnlocked(session_host_uuid, txn_id_str)) {
    return false;
  }
  ++in_flight_acquires_[txn_id];
  return true;
}

void ObjectLockInfoManager::Impl::FinishAcquire(const TransactionId& txn_id) {
  LockGuard lock(mutex_);
  auto it = in_flight_acquires_.find(txn_id);
  if (it == in_flight_acquires_.end()) {
    LOG(DFATAL) << "No in-flight acquire for txn " << txn_id;
    return;
  }
  if (--it->second == 0) {
    in_flight_acquires_.erase(it);
  }
  VLOG(1) << "Finished an in-flight acquire of txn " << txn_id;
}

bool ObjectLockInfoManager::Impl::HasInFlightAcquires(const TransactionId& txn_id) {
  LockGuard lock(mutex_);
  return in_flight_acquires_.contains(txn_id);
}

bool ObjectLockInfoManager::Impl::IsLeaseEpochLive(
    const std::string& session_host_uuid, uint64_t lease_epoch) {
  LockGuard lock(mutex_);
  auto it = object_lock_infos_map_.find(session_host_uuid);
  if (it == object_lock_infos_map_.end()) {
    return false;
  }
  auto l = it->second->LockForRead();
  return l->pb.lease_info().live_lease() && l->pb.lease_info().lease_epoch() == lease_epoch;
}

void ObjectLockInfoManager::Impl::CleanupReleasedTxns(const LeaderEpoch& leader_epoch) {
  const auto now = clock_->Now().ToUint64();
  auto is_expired = [now](const SysObjectLockEntryPB::ReleasedTxnPB& record,
                          uint64_t current_lease_epoch) {
    return record.reject_acquires_until_ht() < now || record.lease_epoch() < current_lease_epoch;
  };
  // Checked under the read lock first, since taking the write lock copies the whole entry.
  std::vector<std::shared_ptr<ObjectLockInfo>> infos_with_expired_records;
  {
    LockGuard lock(mutex_);
    for (const auto& [_, object_info] : object_lock_infos_map_) {
      auto l = object_info->LockForRead();
      const auto current_lease_epoch = l->pb.lease_info().lease_epoch();
      for (const auto& entry : l->pb.released_txns()) {
        if (is_expired(entry.second, current_lease_epoch)) {
          infos_with_expired_records.push_back(object_info);
          break;
        }
      }
    }
  }
  if (infos_with_expired_records.empty()) {
    return;
  }
  std::vector<ObjectLockInfo*> object_infos_to_write;
  std::vector<ObjectLockInfo::WriteLock> write_locks;
  for (const auto& object_info : infos_with_expired_records) {
    auto object_info_lock = object_info->LockForWrite();
    const auto current_lease_epoch = object_info_lock->pb.lease_info().lease_epoch();
    auto& released_txns = *object_info_lock.mutable_data()->pb.mutable_released_txns();
    size_t num_erased = 0;
    for (auto it = released_txns.begin(); it != released_txns.end();) {
      if (is_expired(it->second, current_lease_epoch)) {
        it = released_txns.erase(it);
        ++num_erased;
      } else {
        ++it;
      }
    }
    if (num_erased) {
      VLOG(1) << "Dropping " << num_erased << " released txn records of tserver "
              << object_info->id();
      object_infos_to_write.push_back(object_info.get());
      write_locks.push_back(std::move(object_info_lock));
    }
  }
  if (object_infos_to_write.empty()) {
    return;
  }
  auto write_status = catalog_manager_.sys_catalog()->Upsert(leader_epoch, object_infos_to_write);
  if (!write_status.ok()) {
    LOG(WARNING) << "Failed to drop expired released txn records: " << write_status;
    return;
  }
  for (auto& lock : write_locks) {
    lock.Commit();
  }
}

void ObjectLockInfoManager::Impl::UnlockObject(const TransactionId& txn_id) {
  ReleaseObjectLockRequestPB req;
  req.set_txn_id(txn_id.data(), txn_id.size());
  req.set_request_id(next_request_id());
  if (!PopulateHostInfo(txn_id, req).ok()) {
    return;
  }
  WARN_NOT_OK(UnlockObject(std::move(req)), "Failed to enqueue request for unlock object");
}

void ObjectLockInfoManager::Impl::WaitForLockersMultipleGlobal(
    WaitForLockersMultipleRequestPB&& req, CoarseTimePoint deadline,
    StdStatusCallback&& callback) {
  VLOG(1) << __PRETTY_FUNCTION__ << req.ShortDebugString();

  auto requestor_latest_lease_epoch = GetLeaseEpoch(req.session_host_uuid());
  if (!requestor_latest_lease_epoch || req.lease_epoch() != *requestor_latest_lease_epoch) {
    callback(STATUS_FORMAT(
        InvalidArgument,
        "Requestor has a lease epoch of $0 but the latest valid lease epoch for this tserver is $1",
        req.lease_epoch(), requestor_latest_lease_epoch));
    return;
  }

  LeaderEpoch epoch;
  {
    SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
    auto leader_status = CheckLeaderLockStatus(l, std::nullopt);
    if (!leader_status.ok()) {
      callback(leader_status);
      return;
    }
    epoch = l.epoch();
  }

  auto wait_task = std::make_shared<UpdateAllTServers<WaitForLockersMultipleRequestPB>>(
      master_, catalog_manager_, *this, std::move(req), std::move(callback),
      std::move(deadline), std::nullopt, std::move(epoch), TransactionId::Nil());
  WARN_NOT_OK(wait_task->Launch(), "Failed to launch WaitForLockersMultiple");
}

Status ObjectLockInfoManager::Impl::RefreshYsqlLease(
    const RefreshYsqlLeaseRequestPB& req, RefreshYsqlLeaseResponsePB& resp, rpc::RpcContext& rpc,
    const LeaderEpoch& epoch) {
  if (!req.has_local_request_send_time_ms()) {
    return STATUS(InvalidArgument, "Missing required local_request_send_time_ms");
  }
  auto master_ttl = FLAGS_master_ysql_operation_lease_ttl_ms;
  auto buffer = FLAGS_ysql_operation_lease_ttl_client_buffer_ms;
  CHECK_GT(master_ttl, buffer);
  resp.mutable_info()->set_lease_expiry_time_ms(
      req.local_request_send_time_ms() + master_ttl - buffer);
  // Sanity check that the tserver has already registered with the same instance_seqno.
  RETURN_NOT_OK(master_.ts_manager()->LookupTS(req.instance()));
  RETURN_NOT_OK(CheckLeaseFence(req.instance().permanent_uuid(), req.instance().instance_seqno()));
  auto object_lock_info = GetOrCreateObjectLockInfo(req.instance().permanent_uuid());
  auto lock_variant = VERIFY_RESULT(
      object_lock_info->RefreshYsqlOperationLease(req, MonoDelta::FromMilliseconds(master_ttl)));
  if (auto* lease_info = std::get_if<SysObjectLockEntryPB::LeaseInfoPB>(&lock_variant)) {
    resp.mutable_info()->set_lease_epoch(lease_info->lease_epoch());
    resp.mutable_info()->set_new_lease(false);
    return Status::OK();
  }
  auto* lockp = std::get_if<ObjectLockInfo::WriteLock>(&lock_variant);
  CHECK_NOTNULL(lockp);
  RETURN_NOT_OK(catalog_manager_.sys_catalog()->Upsert(epoch, object_lock_info));
  resp.mutable_info()->set_new_lease(true);
  resp.mutable_info()->set_lease_epoch(lockp->mutable_data()->pb.lease_info().lease_epoch());
  lockp->Commit();
  *resp.mutable_info()->mutable_ddl_lock_entries() = ExportObjectLockInfoForTServer();
  LOG(INFO) << Format(
      "Granting a new ysql op lease to TS $0 ($1). Lease epoch $2", req.instance().permanent_uuid(),
      req.instance().instance_seqno(), resp.info().lease_epoch());
  return Status::OK();
}

Status ObjectLockInfoManager::Impl::RelinquishYsqlLease(
    const RelinquishYsqlLeaseRequestPB& req, RelinquishYsqlLeaseResponsePB& resp,
    rpc::RpcContext& rpc, const LeaderEpoch& epoch) {
  auto object_lock_info = GetOrCreateObjectLockInfo(req.instance().permanent_uuid());
  auto l = object_lock_info->LockForWrite();
  auto& lease_info = l.data().pb.lease_info();
  if (lease_info.instance_seqno() > req.instance().instance_seqno()) {
    // This is a relinquish lease request from a prior instance of the tserver process. Reject.
    return STATUS_FORMAT(
        InvalidArgument,
        "Relinquish lease request for a replaced tserver instance. Instance in request $0, "
        "existing lease info $1",
        req.instance().DebugString(), lease_info.DebugString());
  }
  l.mutable_data()->pb.mutable_lease_info()->set_lease_relinquished(true);
  l.mutable_data()->pb.mutable_lease_info()->set_live_lease(false);
  RETURN_NOT_OK(catalog_manager_.sys_catalog()->Upsert(epoch, object_lock_info));
  l.Commit();
  return Status::OK();
}

std::shared_ptr<CountDownLatch> ObjectLockInfoManager::Impl::ReleaseLocksHeldByExpiredLeaseEpoch(
    const std::string& tserver_uuid, uint64 max_lease_epoch_to_release,
    std::optional<LeaderEpoch> leader_epoch) {
  std::vector<ReleaseObjectLockRequestPB> requests_per_txn;
  VLOG_WITH_FUNC(2) << "Releasing locks for " << tserver_uuid << " up to lease epoch "
                    << max_lease_epoch_to_release;
  {
    const auto& key = tserver_uuid;
    std::shared_ptr<ObjectLockInfo> object_lock_info = GetOrCreateObjectLockInfo(key);
    auto l = object_lock_info->LockForRead();
    // Txns with a persisted release of all their locks are left to RetryFailedReleases.
    std::unordered_set<TransactionId> txns_being_released;
    for (const auto& [_, request] : l->pb.in_progress_release_request()) {
      if (IsReleaseAll(request)) {
        txns_being_released.insert(CHECK_RESULT(FullyDecodeTransactionId(request.txn_id())));
      }
    }
    for (const auto& [lease_epoch, txns_map] : l->pb.lease_epochs()) {
      if (lease_epoch > max_lease_epoch_to_release) {
        continue;
      }
      requests_per_txn.reserve(requests_per_txn.size() + txns_map.transactions().size());
      for (const auto& [txn_id_str, _] : txns_map.transactions()) {
        auto txn_id = CHECK_RESULT(TransactionId::FromString(txn_id_str));
        if (txns_being_released.contains(txn_id)) {
          continue;
        }
        requests_per_txn.push_back(ReleaseObjectLockRequestPB());
        auto& request = requests_per_txn.back();
        request.set_session_host_uuid(tserver_uuid);
        request.set_txn_id(txn_id.data(), txn_id.size());
        request.set_lease_epoch(lease_epoch);
        request.set_request_id(next_request_id());
        request.set_populate_db_catalog_info(requests_per_txn.size() == 1);
        request.set_ignore_lease_epochs_before(max_lease_epoch_to_release + 1);
      }
    }
  }
  VLOG_WITH_FUNC(2) << "Unlocking " << requests_per_txn.size() << " txns";
  auto latch = std::make_shared<CountDownLatch>(requests_per_txn.size());
  for (auto& request : requests_per_txn) {
    auto txn_id = request.txn_id();
    auto session_host_uuid = request.session_host_uuid();
    WARN_NOT_OK(
        UnlockObject(
            std::move(request), [latch](const Status& s) { latch->CountDown(); }, leader_epoch),
        yb::Format("Failed to enqueue request for unlock object $0 $1", session_host_uuid, txn_id));
  }
  return latch;
}

std::unordered_map<std::string, TServerLeaseInfo>
ObjectLockInfoManager::Impl::GetLeaseInfos() const {
  LockGuard lock(mutex_);
  std::unordered_map<std::string, TServerLeaseInfo> result;
  const auto now = MonoTime::Now();
  for (const auto& [uuid, object_info] : object_lock_infos_map_) {
    result[uuid] = TServerLeaseInfo{
        .lease_info = object_info->LockForRead()->pb.lease_info(),
        .time_to_lease_deadline = object_info->ysql_lease_deadline() - now,
    };
  }
  return result;
}

Result<TSDescriptorVector> ObjectLockInfoManager::Impl::PopulateLeaseEpochFloorsAndGetLiveTServers(
    AcquireObjectLockRequestPB& req, std::vector<LiveLeaseSnapshotEntry>* live_leases) const {
  std::unordered_map<std::string, TSDescriptorPtr> descriptors_by_uuid;
  for (auto& desc : master_.ts_manager()->GetAllDescriptors()) {
    descriptors_by_uuid.emplace(desc->id(), std::move(desc));
  }
  auto& floors = *req.mutable_lease_epoch_floors();
  floors.Clear();
  if (live_leases) {
    live_leases->clear();
  }
  TSDescriptorVector live_descriptors;
  bool requestor_lease_live = false;
  std::vector<std::string> uuids_without_descriptor;
  {
    LockGuard lock(mutex_);
    for (const auto& [uuid, object_info] : object_lock_infos_map_) {
      auto l = object_info->LockForRead();
      const auto& lease_info = l->pb.lease_info();
      AddLeaseEpochFloor(uuid, lease_info, floors);
      if (!lease_info.live_lease()) {
        continue;
      }
      if (uuid == req.session_host_uuid() && lease_info.lease_epoch() == req.lease_epoch()) {
        requestor_lease_live = true;
      }
      auto it = descriptors_by_uuid.find(uuid);
      if (it == descriptors_by_uuid.end()) {
        uuids_without_descriptor.push_back(uuid);
        continue;
      }
      live_descriptors.push_back(it->second);
      if (live_leases) {
        live_leases->push_back(LiveLeaseSnapshotEntry{
            .object_lock_info = object_info,
            .lease_epoch = lease_info.lease_epoch(),
        });
      }
    }
  }
  for (const auto& uuid : uuids_without_descriptor) {
    // A tserver that registered after the descriptors were read is bootstrapped with the persisted
    // lock, so it is safe to skip. Otherwise the descriptor is gone, which needs operator
    // intervention since leases are only granted to registered tservers: disabling the persisted
    // ts registry, or removing the tserver with a CLI tool. Skipping such a tserver can let its
    // DMLs run concurrently with a conflicting DDL.
    if (!master_.ts_manager()->LookupTSByUUID(uuid).ok()) {
      LOG(DFATAL) << "TServer " << uuid << " has a live YSQL lease but no tserver descriptor, "
                  << "skipping it in the object lock fanout";
    }
  }
  if (!requestor_lease_live) {
    return STATUS_FORMAT(
        InvalidArgument, "Requestor $0 no longer has a live lease with lease epoch $1",
        req.session_host_uuid(), req.lease_epoch());
  }
  return live_descriptors;
}

void ObjectLockInfoManager::Impl::PopulateLeaseEpochFloorsUnlocked(
    google::protobuf::RepeatedPtrField<tserver::LeaseEpochFloorPB>& floors) const {
  for (const auto& [uuid, object_info] : object_lock_infos_map_) {
    AddLeaseEpochFloor(uuid, object_info->LockForRead()->pb.lease_info(), floors);
  }
}

void ObjectLockInfoManager::Impl::BootstrapLocksPostLoad() {
  CHECK_OK(ts_local_lock_manager_during_catalog_loading()->BootstrapDdlObjectLocks(
      ExportObjectLockInfoForMaster()));
}

void ObjectLockInfoManager::Impl::UpdateObjectLocks(
    const std::string& tserver_uuid, std::shared_ptr<ObjectLockInfo> info) {
  // While holding locks concurrently, the established lock order is mutex_ -> LockFor(Read/Write).
  LockGuard lock(mutex_);
  auto [it, inserted] = object_lock_infos_map_.insert_or_assign(tserver_uuid, info);
  DCHECK(inserted) << "UpdateObjectLocks called for an existing tserver_uuid " << tserver_uuid;
  auto object_lock_info = it->second->LockForRead();
  for (const auto& [lease_epoch, txns_map] : object_lock_info.data().pb.lease_epochs()) {
    for (const auto& [txn_id_str, _] : txns_map.transactions()) {
      auto txn_id_res = TransactionId::FromString(txn_id_str);
      if (txn_id_res.ok()) {
        txn_host_info_map_[*txn_id_res] = TxnHostInfo{tserver_uuid, lease_epoch};
      } else {
        LOG(DFATAL) << "Unable to decode transaction id from " << txn_id_str << ": "
                    << txn_id_res.status();
      }
    }
  }

  uint64_t max_seen_request_id = 0;
  for (const auto& [_, request] : object_lock_info.data().pb.in_progress_release_request()) {
    max_seen_request_id = std::max(max_seen_request_id, request.request_id());
  }
  // It is ok if we reuse request ids from requests that are completed.
  next_request_id_ = std::max(next_request_id_.load(), max_seen_request_id + 1);
}

void ObjectLockInfoManager::Impl::RelaunchInProgressRequests(
    const LeaderEpoch& leader_epoch, const std::string& tserver_uuid) {
  std::vector<ReleaseObjectLockRequestPB> requests;
  const auto& key = tserver_uuid;
  {
    std::shared_ptr<ObjectLockInfo> object_lock_info = GetOrCreateObjectLockInfo(key);
    auto l = object_lock_info->LockForRead();
    for (const auto& [_, request] : l.data().pb.in_progress_release_request()) {
      requests.push_back(request);
    }
  }
  VLOG(1) << __func__ << " for " << tserver_uuid << " " << requests.size() << " requests";
  for (auto& request : requests) {
    WARN_NOT_OK(
        UnlockObject(std::move(request), std::nullopt /* callback */, leader_epoch),
        "Failed to enqueue request for unlock object");
  }
}

void ObjectLockInfoManager::Impl::Clear() {
  catalog_manager_.AssertLeaderLockAcquiredForWriting();
  tserver::TSLocalLockManagerPtr old_local_lock_manager;
  {
    LockGuard lock(mutex_);
    object_lock_infos_map_.clear();
    unacked_release_tservers_.clear();
    release_failures_.clear();
    fenced_tservers_.clear();
    old_local_lock_manager = std::exchange(
        local_lock_manager_,
        std::make_shared<tserver::TSLocalLockManager>(
            clock_, master_.tablet_server(), master_, lock_manager_thread_pool_.get(),
            master_.metric_entity()));
    // Otherwise Start() has not run yet and will start it.
    if (waiting_txn_registry_) {
      local_lock_manager_->Start(waiting_txn_registry_.get());
    }
  }
  // Shutdown waits for in-progress requests to drain, so don't hold mutex_ across it.
  if (old_local_lock_manager) {
    old_local_lock_manager->Shutdown();
  }
}

std::optional<uint64_t> ObjectLockInfoManager::Impl::GetLeaseEpoch(const std::string& ts_uuid) {
  LockGuard lock(mutex_);
  auto it = object_lock_infos_map_.find(ts_uuid);
  if (it == object_lock_infos_map_.end()) {
    return std::nullopt;
  }
  return it->second->LockForRead()->pb.lease_info().lease_epoch();
}

void ObjectLockInfoManager::Impl::RecordReleaseOutcome(
    const TabletServerId& ts_uuid, uint64_t request_id, const Status& status) {
  LockGuard lock(mutex_);
  if (status.ok()) {
    auto it = release_failures_.find(ts_uuid);
    if (it != release_failures_.end()) {
      it->second.by_request_id.erase(request_id);
    }
    return;
  }
  auto info_it = object_lock_infos_map_.find(ts_uuid);
  if (info_it == object_lock_infos_map_.end()) {
    return;
  }
  const auto lease_info = info_it->second->LockForRead()->pb.lease_info();
  const auto lease_epoch = lease_info.lease_epoch();
  auto& failures = release_failures_[ts_uuid];
  if (failures.lease_epoch != lease_epoch) {
    failures = ReleaseFailures{.lease_epoch = lease_epoch, .by_request_id = {}};
  }
  const auto now = MonoTime::Now();
  auto& failing =
      failures.by_request_id
          .try_emplace(request_id, FailingRelease{.first_failure = now, .num_failures = 0})
          .first->second;
  ++failing.num_failures;

  const auto fence_after = FLAGS_object_lock_release_fence_after_ms;
  if (fence_after == 0 || fenced_tservers_.contains(ts_uuid) ||
      failing.num_failures < FLAGS_object_lock_release_fence_min_failures ||
      now - failing.first_failure < MonoDelta::FromMilliseconds(fence_after)) {
    return;
  }
  fenced_tservers_.emplace(
      ts_uuid, LeaseFence{
                   .lease_epoch = lease_epoch,
                   .instance_seqno = lease_info.instance_seqno(),
                   .hold_off_until = std::nullopt});
  LOG(WARNING) << Format(
      "Fencing ysql lease epoch $0 of tserver $1: object lock release request $2 has failed $3 "
      "times over $4 while the tserver kept its lease. Last error: $5",
      lease_epoch, ts_uuid, request_id, failing.num_failures, now - failing.first_failure,
      status);
}

void ObjectLockInfoManager::Impl::ReleaseTaskFinished(uint64_t request_id) {
  LockGuard lock(mutex_);
  auto it = in_flight_releases_.find(request_id);
  if (it == in_flight_releases_.end()) {
    LOG(DFATAL) << "Release request " << request_id << " finished but was not in flight";
    return;
  }
  if (--it->second == 0) {
    in_flight_releases_.erase(it);
  }
}

void ObjectLockInfoManager::Impl::SetUnackedReleaseTServers(
    uint64_t request_id, std::optional<UnackedTServers> tservers) {
  LockGuard lock(mutex_);
  if (tservers) {
    unacked_release_tservers_[request_id] = std::move(*tservers);
  } else {
    unacked_release_tservers_.erase(request_id);
  }
}

std::optional<UnackedTServers> ObjectLockInfoManager::Impl::GetUnackedReleaseTServers(
    uint64_t request_id) {
  LockGuard lock(mutex_);
  auto it = unacked_release_tservers_.find(request_id);
  if (it == unacked_release_tservers_.end()) {
    return std::nullopt;
  }
  return it->second;
}

Status ObjectLockInfoManager::Impl::CheckLeaseFence(
    const TabletServerId& ts_uuid, int64_t instance_seqno) {
  LockGuard lock(mutex_);
  auto it = fenced_tservers_.find(ts_uuid);
  if (it == fenced_tservers_.end()) {
    return Status::OK();
  }
  const auto& fence = it->second;
  if (instance_seqno > fence.instance_seqno) {
    LOG(INFO) << Format(
        "Lifting the lease fence of tserver $0: it restarted, instance seqno $1 -> $2", ts_uuid,
        fence.instance_seqno, instance_seqno);
    fenced_tservers_.erase(it);
    release_failures_.erase(ts_uuid);
    return Status::OK();
  }
  if (!fence.hold_off_until) {
    return STATUS_FORMAT(
        IllegalState,
        "Not extending ysql lease epoch $0 of tserver $1, it has been fenced for failing object "
        "lock releases", fence.lease_epoch, ts_uuid);
  }
  if (MonoTime::Now() < *fence.hold_off_until) {
    return STATUS_FORMAT(
        IllegalState,
        "Not granting a ysql lease to tserver $0 until $1, its lease epoch $2 was fenced for "
        "failing object lock releases",
        ts_uuid, *fence.hold_off_until - MonoTime::Now(), fence.lease_epoch);
  }
  LOG(INFO) << "Lease hold-off ended for tserver " << ts_uuid;
  fenced_tservers_.erase(it);
  release_failures_.erase(ts_uuid);
  return Status::OK();
}

void ObjectLockInfoManager::Impl::StartLeaseHoldOffs() {
  LockGuard lock(mutex_);
  for (auto& [ts_uuid, fence] : fenced_tservers_) {
    if (fence.hold_off_until) {
      continue;
    }
    auto it = object_lock_infos_map_.find(ts_uuid);
    if (it != object_lock_infos_map_.end() &&
        it->second->LockForRead()->pb.lease_info().live_lease()) {
      continue;
    }
    fence.hold_off_until =
        MonoTime::Now() + MonoDelta::FromMilliseconds(
                              FLAGS_master_ysql_operation_lease_ttl_ms *
                              FLAGS_object_lock_release_fence_hold_off_lease_periods);
    LOG(INFO) << Format(
        "Fenced ysql lease of tserver $0 has expired, refusing it a new lease until $1", ts_uuid,
        *fence.hold_off_until);
  }
}

void ObjectLockInfoManager::Impl::RetryFailedReleases(const LeaderEpoch& leader_epoch) {
  if (PREDICT_FALSE(FLAGS_TEST_skip_launch_release_request)) {
    return;
  }
  std::vector<ReleaseObjectLockRequestPB> requests;
  {
    LockGuard lock(mutex_);
    for (const auto& [_, object_info] : object_lock_infos_map_) {
      auto l = object_info->LockForRead();
      for (const auto& [request_id, request] : l->pb.in_progress_release_request()) {
        if (!in_flight_releases_.contains(request_id)) {
          requests.push_back(request);
        }
      }
    }
  }
  for (auto& request : requests) {
    VLOG(1) << "Retrying release request " << request.request_id();
    // Per request, so that a backlog of serial relaunches cannot expire it before it is sent.
    const auto deadline =
        CoarseMonoClock::Now() + FLAGS_object_lock_release_retry_timeout_ms * 1ms;
    WARN_NOT_OK(
        UnlockObject(std::move(request), std::nullopt /* callback */, leader_epoch, deadline),
        "Failed to retry release request");
  }
}

void ObjectLockInfoManager::Impl::SchedulePoll() {
  if (poll_running_.exchange(true)) {
    return;
  }
  auto s = catalog_manager_.SubmitBackgroundTask([this] {
    Poll();
    poll_running_.store(false);
  });
  if (!s.ok()) {
    poll_running_.store(false);
    LOG(WARNING) << "Failed to schedule the object lock cleanup poll: " << s << ". Expired ysql "
                 << "leases are not cleaned up and failed releases are not retried, so conflicting "
                 << "DDLs may stay blocked. Fail over the master leader if this persists.";
  }
}

void ObjectLockInfoManager::Impl::Poll() {
  LeaderEpoch leader_epoch;
  {
    SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
    if (!l.IsInitializedAndIsLeader()) {
      return;
    }
    leader_epoch = l.epoch();
  }
  CleanupExpiredLeaseEpochs(leader_epoch);
  StartLeaseHoldOffs();
  RetryFailedReleases(leader_epoch);
  CleanupReleasedTxns(leader_epoch);
}

void ObjectLockInfoManager::Impl::CleanupExpiredLeaseEpochs(const LeaderEpoch& leader_epoch) {
  if (PREDICT_FALSE(FLAGS_TEST_skip_marking_ysql_leases_lost)) {
    return;
  }
  auto current_time = MonoTime::Now();
  std::vector<std::shared_ptr<ObjectLockInfo>> expiring_leases;
  std::vector<std::shared_ptr<ObjectLockInfo>>
      infos_with_expired_lease_epochs;
  {
    LockGuard lock(mutex_);
    for (const auto& [_, object_info] : object_lock_infos_map_) {
      auto object_info_lock = object_info->LockForRead();
      if (object_info_lock->pb.lease_info().live_lease() &&
          current_time > object_info->ysql_lease_deadline()) {
        expiring_leases.push_back(object_info);
      } else {
        for (const auto& [lease_epoch, _] : object_info_lock->pb.lease_epochs()) {
          if (lease_epoch != object_info_lock->pb.lease_info().lease_epoch() ||
              !object_info_lock->pb.lease_info().live_lease()) {
            infos_with_expired_lease_epochs.push_back(object_info);
            break;
          }
        }
      }
    }
  }
  if (expiring_leases.empty() && infos_with_expired_lease_epochs.empty()) {
    return;
  }
  // Loop again through the expiring leases to confirm mutations by acquiring the write locks.
  std::vector<ObjectLockInfo*> object_infos_to_write;
  std::vector<ObjectLockInfo::WriteLock> write_locks;
  for (const auto& object_info : expiring_leases) {
    auto object_info_lock = object_info->LockForWrite();
    if (object_info_lock->pb.lease_info().live_lease() &&
        current_time > object_info->ysql_lease_deadline()) {
      LOG(INFO) << Format(
          "Tserver $0, instance seqno $1 with ysql lease epoch $2 has just lost its lease",
          object_info->id(), object_info_lock->pb.lease_info().instance_seqno(),
          object_info_lock->pb.lease_info().lease_epoch());
      object_info_lock.mutable_data()->pb.mutable_lease_info()->set_live_lease(false);
      object_infos_to_write.push_back(object_info.get());
      if (object_info_lock->pb.lease_epochs_size() > 0) {
        infos_with_expired_lease_epochs.push_back(object_info);
      }
      write_locks.push_back(std::move(object_info_lock));
    }
  }
  auto write_status = catalog_manager_.sys_catalog()->Upsert(leader_epoch, object_infos_to_write);
  if (!write_status.ok()) {
    LOG(WARNING) << Format(
        "Object lock cleanup task failed to mark leases for tservers $0 as expired, got error: $1",
        yb::ToString(std::ranges::views::transform(
            object_infos_to_write, [](const auto& object_lock) { return object_lock->id(); })),
        write_status);
    return;
  }
  for (auto& lock : write_locks) {
    lock.Commit();
  }
  for (const auto& object_info : infos_with_expired_lease_epochs) {
    auto it = expired_lease_epoch_cleanup_tasks_.find(object_info->id());
    if (it != expired_lease_epoch_cleanup_tasks_.end() && it->second->count() > 0) {
      // Already a task in progress to clean this up.
      continue;
    }
    std::optional<uint64_t> max_lease_epoch_to_clean;
    uint64_t min_lease_epoch_to_keep;
    {
      auto object_info_lock = object_info->LockForRead();
      min_lease_epoch_to_keep = object_info_lock->pb.lease_info().live_lease()
                                    ? object_info_lock->pb.lease_info().lease_epoch()
                                    : std::numeric_limits<uint64_t>::max();
      for (const auto& [lease_epoch, _] : object_info_lock->pb.lease_epochs()) {
        if (lease_epoch >= min_lease_epoch_to_keep) {
          continue;
        }
        max_lease_epoch_to_clean = max_lease_epoch_to_clean
                                       ? std::max(*max_lease_epoch_to_clean, lease_epoch)
                                       : lease_epoch;
      }
      if (!max_lease_epoch_to_clean) {
        continue;
      }
    }
    expired_lease_epoch_cleanup_tasks_[object_info->id()] = ReleaseLocksHeldByExpiredLeaseEpoch(
        object_info->id(), *max_lease_epoch_to_clean, leader_epoch);
  }
  // todo(zdrudi): GC tasks which have finished. maybe do that first in this function.
}

template <class Req>
UpdateAllTServers<Req>::UpdateAllTServers(
    Master& master, CatalogManager& catalog_manager, ObjectLockInfoManager::Impl& olm, Req&& req,
    StdStatusCallback&& callback, CoarseTimePoint deadline,
    std::optional<uint64_t> requestor_latest_lease_epoch, LeaderEpoch epoch, TransactionId txn_id)
    : master_(master),
      catalog_manager_(catalog_manager),
      object_lock_info_manager_(olm),
      req_(std::move(req)),
      txn_id_(std::move(txn_id)),
      epoch_(std::move(epoch)),
      callback_(std::move(callback)),
      requestor_latest_lease_epoch_(requestor_latest_lease_epoch),
      deadline_(deadline),
      trace_(Trace::CurrentTrace()),
      wait_state_(ash::WaitStateInfo::CurrentWaitState()) {
  VLOG(3) << __PRETTY_FUNCTION__;
}

template <class Req>
UpdateAllTServers<Req>::UpdateAllTServers(
    Master& master, CatalogManager& catalog_manager, ObjectLockInfoManager::Impl& olm, Req&& req,
    std::optional<StdStatusCallback>&& callback, LeaderEpoch leader_epoch, TransactionId txn_id,
    CoarseTimePoint deadline)
    : master_(master),
      catalog_manager_(catalog_manager),
      object_lock_info_manager_(olm),
      req_(std::move(req)),
      txn_id_(std::move(txn_id)),
      epoch_(std::move(leader_epoch)),
      callback_(std::move(callback)),
      deadline_(deadline),
      trace_(Trace::CurrentTrace()),
      wait_state_(ash::WaitStateInfo::CurrentWaitState()) {
  VLOG(3) << __PRETTY_FUNCTION__;
}

template <class Req>
void UpdateAllTServers<Req>::Done(size_t i, const Status& s) {
  if (s.ok() || object_lock_info_manager_.TabletServerHasLiveLease(ts_descriptors_[i]->id())) {

    statuses_[i] = s;
  } else {
    VLOG(3) << Format(
        "Ignoring status for tserver $0 because it does not have a live lease",
        ts_descriptors_[i]->id());
    // If the tablet server does not have a live lease then ignore it.
    statuses_[i] = Status::OK();
  }
  if constexpr (kIsReleaseRequest<Req>) {
    object_lock_info_manager_.RecordReleaseOutcome(
        ts_descriptors_[i]->id(), req_.request_id(), statuses_[i]);
  }
  TRACE_TO(
      trace(), "Done $0 ($1) : $2", i, ts_descriptors_[i]->permanent_uuid(),
      statuses_[i].ToString());
  // No early return on an error: release retries and fencing use every tserver's own outcome.
  if (--ts_pending_ == 0) {
    CheckForDone();
  }
}

template <>
std::shared_ptr<RetrySpecificTSRpcTask>
UpdateAllTServers<AcquireObjectLockRequestPB>::TServerTaskFor(
    const TabletServerId& ts_uuid, StdStatusCallback&& callback) {
  return std::make_shared<
      master::UpdateTServer<AcquireObjectLockRequestPB, AcquireObjectLockResponsePB>>(
      master_, catalog_manager_.AsyncTaskPool(), ts_uuid, this->shared_from_this(),
      std::move(callback));
}

template <>
std::shared_ptr<RetrySpecificTSRpcTask>
UpdateAllTServers<ReleaseObjectLockRequestPB>::TServerTaskFor(
    const TabletServerId& ts_uuid, StdStatusCallback&& callback) {
  return std::make_shared<
      master::UpdateTServer<ReleaseObjectLockRequestPB, ReleaseObjectLockResponsePB>>(
      master_, catalog_manager_.AsyncTaskPool(), ts_uuid, this->shared_from_this(),
      std::move(callback));
}

template <>
std::shared_ptr<RetrySpecificTSRpcTask>
UpdateAllTServers<WaitForLockersMultipleRequestPB>::TServerTaskFor(
    const TabletServerId& ts_uuid, StdStatusCallback&& callback) {
  return std::make_shared<
      master::UpdateTServer<WaitForLockersMultipleRequestPB, WaitForLockersMultipleResponsePB>>(
      master_, catalog_manager_.AsyncTaskPool(), ts_uuid, this->shared_from_this(),
      std::move(callback));
}

template <class Req>
std::string UpdateAllTServers<Req>::LogPrefix() const {
  if constexpr (std::is_same_v<Req, WaitForLockersMultipleRequestPB>) {
    return "WaitForLockersMultiple ";
  } else {
    return Format(
        "$0 txn: $1 subtxn_id: $2 ",
        (kIsReleaseRequest<Req> ? "ReleaseObjectLock" : "AcquireObjectLock"), txn_id_.ToString(),
        (req_.has_subtxn_id() ? yb::ToString(req_.subtxn_id()) : "<none>"));
  }
}

template <class Req>
Result<bool> UpdateAllTServers<Req>::LaunchRpcs() {
  ts_descriptors_ = object_lock_info_manager_.GetAllTSDescriptorsWithALiveLease(
      kIsReleaseRequest<Req> ? &live_leases_ : nullptr);
  if constexpr (kIsReleaseRequest<Req>) {
    // A retry goes only to the tservers whose last attempt failed, and only while they keep the
    // lease that attempt was sent under. A newer lease was bootstrapped after this release was
    // persisted, which excludes its locks.
    if (auto unacked = object_lock_info_manager_.GetUnackedReleaseTServers(req_.request_id())) {
      TSDescriptorVector descriptors;
      std::vector<LiveLeaseSnapshotEntry> live_leases;
      for (size_t i = 0; i < ts_descriptors_.size(); ++i) {
        auto it = unacked->find(ts_descriptors_[i]->id());
        if (it != unacked->end() && it->second == live_leases_[i].lease_epoch) {
          descriptors.push_back(std::move(ts_descriptors_[i]));
          live_leases.push_back(std::move(live_leases_[i]));
        }
      }
      ts_descriptors_ = std::move(descriptors);
      live_leases_ = std::move(live_leases);
    }
  }
  statuses_ = std::vector<Status>{ts_descriptors_.size(), STATUS(Uninitialized, "")};
  return DoLaunchRpcs();
}

template <>
Result<bool> UpdateAllTServers<AcquireObjectLockRequestPB>::LaunchRpcs() {
  ts_descriptors_ =
      VERIFY_RESULT(object_lock_info_manager_.PopulateLeaseEpochFloorsAndGetLiveTServers(
          req_, num_relaunches_ == 0 ? &live_leases_ : nullptr));
  statuses_ = std::vector<Status>{ts_descriptors_.size(), STATUS(Uninitialized, "")};
  return DoLaunchRpcs();
}

template <class Req>
Status UpdateAllTServers<Req>::Launch() {
  TRACE_FUNC();
  if (auto s = BeforeRpcs(); !s.ok()) {
    DoCallbackAndRespond(s);
    return Status::OK();
  }
  auto launched = LaunchRpcs();
  if (!launched.ok()) {
    DoCallbackAndRespond(launched.status());
  } else if (!*launched) {
    CheckForDone();
  }
  return Status::OK();
}

template <class Req>
bool UpdateAllTServers<Req>::DoLaunchRpcs() {
  // Once the last task is scheduled, its Done may run CheckForDone, which can relaunch and
  // reassign ts_descriptors_. So ts_descriptors_ must not be read after scheduling the last task.
  const auto num_tservers = ts_descriptors_.size();
  TRACE("Launching for $0 TServers", num_tservers);
  ts_pending_ = num_tservers;
  if (!ts_pending_) {
    return false;
  }
  VLOG(1) << __func__ << " launching for " << num_tservers << " tservers.";
  for (size_t i = 0; i < num_tservers; ++i) {
    auto ts_uuid = ts_descriptors_[i]->permanent_uuid();
    VLOG(1) << "Launching for " << ts_uuid;

    auto task = TServerTaskFor(
        ts_uuid,
        std::bind(&UpdateAllTServers<Req>::Done, this->shared_from_this(), i, _1));
    auto s = catalog_manager_.ScheduleTask(task);
    if (!s.ok()) {
      // Calls Done through the task's finisher, unless ScheduleTask already aborted the task (and
      // so called Done). In that case Done may have relaunched, so req_ must not be read here.
      task->AbortAndReturnPrevState(s.CloneAndPrepend(Format(
          "Failed to schedule $0 request to tserver $1", ObjectLockOpName<Req>(), ts_uuid)));
    }
  }
  return true;
}

template <class Req>
void UpdateAllTServers<Req>::DoCallbackAndRespond(const Status& s) {
  TRACE("$0: $1 $2", __func__, ObjectLockOpName<Req>(), s.ToString());
  VLOG_WITH_FUNC(2) << ObjectLockOpName<Req>() << " " << s.ToString();
  WARN_NOT_OK(
      s, yb::Format(
             "$0Failed.$1", LogPrefix(),
             kIsReleaseRequest<Req>
                 ? " Release request was persisted, and will be retried by the cleanup poller."
                 : ""));
  if constexpr (kIsReleaseRequest<Req>) {
    // An empty set on failure means all tservers acked and the retry only redoes AfterRpcs.
    std::optional<UnackedTServers> unacked;
    if (!s.ok()) {
      unacked.emplace();
      for (size_t i = 0; i < statuses_.size(); ++i) {
        if (!statuses_[i].ok()) {
          unacked->emplace(ts_descriptors_[i]->id(), live_leases_[i].lease_epoch);
        }
      }
    }
    object_lock_info_manager_.SetUnackedReleaseTServers(req_.request_id(), std::move(unacked));
    object_lock_info_manager_.ReleaseTaskFinished(req_.request_id());
  }
  if (callback_) {
    // The release is persisted and the master retries it, so the caller must not.
    (*callback_)(kIsReleaseRequest<Req> ? Status::OK() : s);
  }
}

template <class Req>
void UpdateAllTServers<Req>::CheckForDone() {
  for (size_t i = 0; i < statuses_.size(); ++i) {
    const auto& status = statuses_[i];
    if (!status.ok()) {
      LOG(WARNING) << Format(
                          "Error from tserver $0 for forwarded $1 object lock request",
                          ts_descriptors_[i]->permanent_uuid(),
                          ObjectLockOpName<Req>())
                   << status;
      // A master that lost leadership has a stale view of the tservers' leases, and its fanout can
      // fail because of that alone. Report it as not the leader so the client retries on the new
      // leader.
      Status leader_status;
      {
        SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
        leader_status = CheckLeaderLockStatus(l, epoch_);
      }
      DoCallbackAndRespond(
          leader_status.ok() ? status : STATUS(IllegalState, kNotTheMasterLeader));
      return;
    }
  }
  auto relaunched = RelaunchIfNecessary();
  if (!relaunched.ok()) {
    DoCallbackAndRespond(relaunched.status());
    return;
  }
  if (*relaunched) {
    return;
  }
  DoneAll();
}

template <class Req>
Result<bool> UpdateAllTServers<Req>::RelaunchIfNecessary() {
  return false;
}

// A tserver dropped from the fanout for losing its lease never acked, so recipients still hold the
// floor computed for its old lease and would admit its stale ops. Relaunch to all live tservers
// with fresh floors, and stop tracking the tservers whose lease change was just covered.
// Only tservers of the initial fanout are tracked: a tserver that got its lease later was
// bootstrapped with this persisted lock, so its conflicting ops block on the lock locally.
template <>
Result<bool> UpdateAllTServers<AcquireObjectLockRequestPB>::RelaunchIfNecessary() {
  TEST_PAUSE_IF_FLAG(TEST_pause_obj_lock_acquire_before_relaunch_check);
  std::vector<std::string> changed_uuids;
  {
    // A master that lost leadership no longer gets lease updates, so it could miss a lease change
    // and grant the lock without propagating the new floor.
    SCOPED_LEADER_SHARED_LOCK(leader_lock, &catalog_manager_);
    RETURN_NOT_OK(CheckLeaderLockStatus(leader_lock, epoch_));
    std::erase_if(live_leases_, [&changed_uuids](const LiveLeaseSnapshotEntry& entry) {
      auto l = entry.object_lock_info->LockForRead();
      const auto& lease_info = l->pb.lease_info();
      if (lease_info.live_lease() && lease_info.lease_epoch() == entry.lease_epoch) {
        return false;
      }
      changed_uuids.push_back(entry.object_lock_info->id());
      return true;
    });
  }
  if (changed_uuids.empty()) {
    return false;
  }
  ++num_relaunches_;
  LOG_WITH_PREFIX(INFO) << "YSQL lease of tservers " << AsString(changed_uuids)
                        << " changed during the fanout, relaunch " << num_relaunches_
                        << " with fresh lease epoch floors";
  TRACE_TO(trace(), "Relaunching");
  return LaunchRpcs();
}

template <class Req>
Status UpdateAllTServers<Req>::DoPersistRequestUnlocked(const ScopedLeaderSharedLock& l) {
  // Persist the request.
  RETURN_NOT_OK(CheckLeaderLockStatus(l, epoch_));
  auto s = object_lock_info_manager_.PersistRequest(epoch_, req_, txn_id_);
  if (!s.ok()) {
    LOG(WARNING) << "Failed to update object lock " << s;
    return s.CloneAndReplaceCode(Status::kRemoteError);
  }
  return Status::OK();
}

template <class Req>
Status UpdateAllTServers<Req>::DoPersistRequest() {
  SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
  return DoPersistRequestUnlocked(l);
}

template <class Req>
Status UpdateAllTServers<Req>::BeforeRpcs() {
  return Status::OK();
}

// Under the leader lock, so that an acquire from an earlier epoch can't write into the in-memory
// state that the catalog load clears and rebuilds.
template <>
Status UpdateAllTServers<AcquireObjectLockRequestPB>::BeforeRpcs() {
  TRACE_FUNC();
  TEST_PAUSE_IF_FLAG(TEST_pause_obj_lock_acquire_before_persist);
  return DoPersistRequest();
}

template <>
Status UpdateAllTServers<AcquireObjectLockRequestPB>::AfterRpcs() {
  TRACE_FUNC();
  return Status::OK();
}

template <>
Status UpdateAllTServers<ReleaseObjectLockRequestPB>::AfterRpcs() {
  TRACE_FUNC();
  VLOG_WITH_FUNC(2);
  TEST_PAUSE_IF_FLAG(TEST_pause_obj_lock_release_before_persist);
  SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
  // Persist before releasing locally: otherwise a conflicting acquire could be persisted while this
  // lock still is, and a new leader's lock manager bootstrap fails on the conflict.
  RETURN_NOT_OK(DoPersistRequestUnlocked(l));
#ifndef NDEBUG
  {
    auto txn_id = txn_id_;
    DEBUG_ONLY_TEST_SYNC_POINT_CALLBACK(
        "UpdateAllTServers<ReleaseObjectLockRequestPB>::AfterRpcs:BeforeLocalRelease", &txn_id);
  }
#endif
  auto local_lock_manager = object_lock_info_manager_.ts_local_lock_manager();
  Status status;
  if (PREDICT_FALSE(FLAGS_TEST_fail_master_local_release_once)) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_master_local_release_once) = false;
    status = STATUS(TimedOut, "TEST_fail_master_local_release_once");
  } else {
    status = ResultToStatus(local_lock_manager->ReleaseObjectLocks(req_, GetClientDeadline()));
  }
  if (status.ok()) {
    return Status::OK();
  }
  // Mark the request in progress again so that RetryFailedReleases redoes AfterRpcs. The lock is
  // no longer persisted, so a new leader would also rebuild its lock manager without it.
  LOG(WARNING) << LogPrefix() << "Lock was released at all tservers and persisted as released, but "
               << "releasing it in the master leader's local lock manager failed, will retry: "
               << status;
  auto req_to_retry = req_;
  req_to_retry.clear_db_catalog_version_data();
  req_to_retry.clear_db_catalog_inval_messages_data();
  auto add_status = object_lock_info_manager_.AddToInProgress(epoch_, req_to_retry);
  if (!add_status.ok()) {
    LOG(ERROR) << LogPrefix() << "Failed to mark the release in progress again for a retry: "
               << add_status << ". Nothing retries the local release, so the stale lock keeps "
               << "blocking conflicting DDLs. Fail over the master leader: the new leader "
               << "rebuilds its local lock manager from the persisted state, which no longer has "
               << "this lock.";
  }
  return status.CloneAndReplaceCode(Status::kRemoteError);
}

template <class Req>
void UpdateAllTServers<Req>::DoneAll() {
  ADOPT_TRACE(trace());
  TRACE_FUNC();
  DoCallbackAndRespond(AfterRpcs());
}

template <>
Status UpdateAllTServers<WaitForLockersMultipleRequestPB>::AfterRpcs() {
  TRACE_FUNC();
  VLOG_WITH_FUNC(2);
  SCOPED_LEADER_SHARED_LOCK(l, &catalog_manager_);
  RETURN_NOT_OK(CheckLeaderLockStatus(l, epoch_));
  return Status::OK();
}

template <class Req, class Resp>
UpdateTServer<Req, Resp>::UpdateTServer(
    Master& master, ThreadPool* callback_pool, const TabletServerId& ts_uuid,
    std::shared_ptr<UpdateAll<Req>> shared_all_tservers, StdStatusCallback&& callback)
    : RetrySpecificTSRpcTask(&master, callback_pool, ts_uuid, /* async_task_throttler */ nullptr),
      callback_(std::move(callback)),
      shared_all_tservers_(shared_all_tservers) {
  deadline_.MakeAtMost(ToSteady(shared_all_tservers_->GetClientDeadline()));
}

template <>
bool UpdateTServer<AcquireObjectLockRequestPB, AcquireObjectLockResponsePB>::SendRequest(
    int attempt) {
  VLOG_WITH_PREFIX(3) << __func__ << " attempt " << attempt;
  if (SkipRequestIfLeaseExpired()) {
    return true;
  }
  ADOPT_WAIT_STATE(shared_all_tservers_->wait_state());
  ts_proxy_->AcquireObjectLocksAsync(request(), &resp_, &rpc_, BindRpcCallback());
  return true;
}

template <>
bool UpdateTServer<ReleaseObjectLockRequestPB, ReleaseObjectLockResponsePB>::SendRequest(
    int attempt) {
  VLOG_WITH_PREFIX(3) << __func__ << " attempt " << attempt;
  if (SkipRequestIfLeaseExpired()) {
    return true;
  }
  ADOPT_WAIT_STATE(shared_all_tservers_->wait_state());
  ts_proxy_->ReleaseObjectLocksAsync(request(), &resp_, &rpc_, BindRpcCallback());
  return true;
}

template <>
bool UpdateTServer<WaitForLockersMultipleRequestPB, WaitForLockersMultipleResponsePB>::SendRequest(
    int attempt) {
  VLOG_WITH_PREFIX(3) << __func__ << " attempt " << attempt;
  if (SkipRequestIfLeaseExpired()) {
    return true;
  }
  ADOPT_WAIT_STATE(shared_all_tservers_->wait_state());
  ts_proxy_->WaitForLockersMultipleAsync(request(), &resp_, &rpc_, BindRpcCallback());
  return true;
}

template <class Req, class Resp>
bool UpdateTServer<Req, Resp>::SkipRequestIfLeaseExpired() {
  auto lease_deadline = shared_all_tservers_->LiveLeaseDeadline(permanent_uuid_);
  if (!lease_deadline) {
    LOG_WITH_PREFIX(WARNING) << "TServer no longer has a live lease. Ignoring this tserver for "
                             << "object lock " << ObjectLockOpName<Req>() << " request";
  } else if (MonoTime::Now() > *lease_deadline) {
    // The tserver is likely gone, and an RPC to a host that drops packets would block until its
    // timeout. But it can't be dropped yet: until the lease is marked lost, a late refresh still
    // extends the same lease epoch, and the tserver would keep serving without this lock.
    LOG_WITH_PREFIX(INFO) << "Lease deadline passed but the lease isn't marked lost yet. Not "
                          << "sending object lock " << ObjectLockOpName<Req>() << " request";
    waiting_for_lease_loss_ = true;
  } else {
    return false;
  }
  // Do not count this attempt against the retry cap and backoff delay calculation, unless we're
  // under kMinDelayToLeaseLossMs (to avoid very frequent retries).
  if (max_delay_ms() == kMinDelayToLeaseLossMs) {
    --attempt_;
  }
  // SendRequest runs on a reactor thread for retries. Completing the task can run AfterRpcs, which
  // writes to the sys catalog, and failing it checks the leader status in CheckForDone. So finish
  // as if an RPC returned: RpcCallback moves the rest to the callback pool, where HandleResponse
  // retries or, seeing no error, completes the task.
  resp_.Clear();
  RpcCallback();
  return true;
}

template <class Req, class Resp>
int UpdateTServer<Req, Resp>::max_delay_ms() {
  // Without a live lease, the next SendRequest drops the tserver, so retry soon. The lease can be
  // lost after HandleResponse checked it, or the attempt can fail before reaching SendRequest.
  int64_t delay_ms = kMinDelayToLeaseLossMs;
  if (auto lease_deadline = shared_all_tservers_->LiveLeaseDeadline(permanent_uuid_)) {
    const auto lease_lost_by =
        *lease_deadline + MonoDelta::FromMilliseconds(FLAGS_object_lock_cleanup_interval_ms);
    delay_ms = std::max(
        lease_lost_by.GetDeltaSince(MonoTime::Now()).ToMilliseconds(), kMinDelayToLeaseLossMs);
  }
  return narrow_cast<int>(std::min<int64_t>(RetrySpecificTSRpcTask::max_delay_ms(), delay_ms));
}

template <class Req, class Resp>
void UpdateTServer<Req, Resp>::HandleResponse(int attempt) {
  VLOG_WITH_PREFIX(3) << __func__ << " response is " << yb::ToString(resp_)
                      << " for tserver: " << permanent_uuid_;
  if (std::exchange(waiting_for_lease_loss_, false)) {
    // No RPC was sent. Leave the task running so that DoRpcCallback schedules the next attempt.
    return;
  }
  if (!resp_.has_error()) {
    TransitionToCompleteState();
    return;
  }
  auto status = StatusFromPB(resp_.error().status());
  if (!shared_all_tservers_->TabletServerHasLiveLease(permanent_uuid_)) {
    LOG_WITH_PREFIX(WARNING) << Format(
        "TServer no longer has a live lease. Ignoring this tserver for object lock $0 request, "
        "status: $1",
        ObjectLockOpName<Req>(), status);
    TransitionToCompleteState();
    return;
  }
  if (auto s = shared_all_tservers_->CheckCanRetry(); !s.ok()) {
    LOG_WITH_PREFIX(INFO) << "Not retrying after " << status << ": " << s;
    TransitionToFailedState(
        server::MonitoredTaskState::kRunning,
        s.CloneAndAppend(Format("tserver error: $0", status)));
    return;
  }
  // Upon ysql lease changes, the object lock manager fails outstanding lock requests with
  // ShutdownInProgress. Can retry the request to prevent exclusive lock requests from failing
  // due to ysql lease membership changes w.r.t master leader's view.
  if (status.IsShutdownInProgress()) {
    return;
  }
  // The tserver either doesn't have a live lease or it doesn't have the expected lease epoch.
  // The tserver possibly crashed and restarted, or an acquire lease request raced with this lock
  // request. In either case we retry.
  if (resp_.error().code() == TabletServerErrorPB::INVALID_YSQL_LEASE) {
    return;
  }
  TransitionToFailedState(server::MonitoredTaskState::kRunning, status);
}

template <class Req, class Resp>
void UpdateTServer<Req, Resp>::Finished(const Status& status) {
  VLOG_WITH_PREFIX(3) << __func__ << " (" << status << ")";
  callback_(status);
}

template <class Req>
Req AddRecipientLeaseEpoch(const Req& req, uint64_t recipient_lease_epoch) {
  auto decorated_req = req;
  decorated_req.set_recipient_lease_epoch(recipient_lease_epoch);
  return decorated_req;
}

template <class Req, class Resp>
Req UpdateTServer<Req, Resp>::request() const {
  auto recipient_lease_epoch = shared_all_tservers_->GetLeaseEpoch(permanent_uuid_);
  if (recipient_lease_epoch.has_value()) {
    return AddRecipientLeaseEpoch(shared_all_tservers_->request(), *recipient_lease_epoch);
  }
  return shared_all_tservers_->request();
}

template <class Req, class Resp>
bool UpdateTServer<Req, Resp>::RetryTaskAfterRPCFailure(const Status& status) {
  if (!shared_all_tservers_->TabletServerHasLiveLease(permanent_uuid_)) {
    LOG_WITH_PREFIX(WARNING) << "TServer no longer has a live lease. "
                             << "Ignoring this tserver, rpc status: " << rpc_.status();
    return false;
  }
  // Fail the task, as HandleResponse does: returning false would complete it with OK, and the
  // fanout would count this tserver as having acked.
  if (auto s = shared_all_tservers_->CheckCanRetry(); !s.ok()) {
    LOG_WITH_PREFIX(INFO) << "Not retrying after rpc status " << rpc_.status() << ": " << s;
    TransitionToFailedState(
        server::MonitoredTaskState::kRunning,
        s.CloneAndAppend(Format("rpc status: $0", rpc_.status())));
  }
  return true;
}

}  // namespace master
}  // namespace yb
