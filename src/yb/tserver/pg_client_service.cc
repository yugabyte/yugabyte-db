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

#include "yb/tserver/pg_client_service.h"

#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <queue>
#include <ranges>
#include <set>
#include <span>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/client/client.h"
#include "yb/client/client_error.h"
#include "yb/client/error.h"
#include "yb/client/meta_cache.h"
#include "yb/client/namespace_info.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/stateful_services/pg_cron_leader_service_client.h"
#include "yb/client/table.h"
#include "yb/client/table_info.h"
#include "yb/client/tablet_server.h"
#include "yb/client/transaction.h"
#include "yb/client/transaction_pool.h"
#include "yb/client/transaction_status_tablets.h"
#include "yb/client/yb_op.h"

#include "yb/common/pg_types.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/wire_protocol.h"

#include "yb/docdb/object_lock_shared_state_manager.h"

#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_backup.pb.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/local_call.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_context.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/rpc_introspection.pb.h"
#include "yb/rpc/scheduler.h"

#include "yb/server/server_base.h"

#include "yb/tserver/pg_create_table.h"
#include "yb/tserver/pg_client_session.h"
#include "yb/tserver/pg_client_session_util.h"
#include "yb/tserver/session_registry.h"
#include "yb/tserver/pg_db_cache.h"
#include "yb/tserver/pg_request_sequencer.h"
#include "yb/tserver/pg_response_cache.h"
#include "yb/tserver/pg_sequence_cache.h"
#include "yb/tserver/pg_session_guard.h"
#include "yb/tserver/pg_session_worker.h"
#include "yb/tserver/pg_shared_mem_pool.h"
#include "yb/tserver/pg_table_cache.h"
#include "yb/tserver/pg_txn_snapshot_manager.h"
#include "yb/tserver/stateful_services/pg_auto_analyze_table.h"
#include "yb/tserver/stateful_services/stateful_service_base.h"
#include "yb/tserver/tablet_server_interface.h"
#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_service.proxy.h"
#include "yb/tserver/tserver_shared_mem.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/ts_local_lock_manager.h"
#include "yb/tserver/ysql_advisory_lock_table.h"

#include "yb/util/debug-util.h"
#include "yb/util/flags/flag_tags.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/random_util.h"
#include "yb/util/result.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"
#include "yb/util/thread.h"
#include "yb/util/tsan_util.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/cql/ql/util/statement_result.h"

using namespace std::literals;
using namespace std::placeholders;

DEFINE_UNKNOWN_uint64(pg_client_session_expiration_ms, 60000,
                      "Pg client session expiration time in milliseconds.");

DECLARE_bool(pg_client_run_local_reads_on_session_thread);
DECLARE_bool(pg_client_use_shared_memory);

DEFINE_RUNTIME_int32(get_locks_status_max_retry_attempts, 5,
                     "Maximum number of retries that will be performed for GetLockStatus "
                     "requests that fail in the validation phase due to unseen responses from "
                     "some of the involved tablets.");

DEFINE_RUNTIME_int32(pg_locks_max_tablet_lookup_retries, 5,
                     "Maximum number of retries when fetching tablet locations during "
                     "pg_locks queries. Retries occur when tablets have no elected leader "
                     "or when handling tablet splits.");

DEFINE_RUNTIME_int32(pg_locks_retry_delay_ms, 200,
                     "Delay in milliseconds between retries during pg_locks operations. "
                     "Applied when  retrying tablet location lookups and GetLockStatus requests");

DEFINE_test_flag(uint64, delay_before_get_old_transactions_heartbeat_intervals, 0,
                 "When non-zero, we sleep for set transaction heartbeat interval periods before "
                 "fetching old transactions. This delay is implemented to ensure that the "
                 "information returned for yb_lock_status is more up-to-date. Currently, the flag "
                 "is used in tests alone.");

DEFINE_test_flag(uint64, delay_before_get_locks_status_ms, 0,
                 "When non-zero, we sleep for set number of milliseconds after fetching involved "
                 "tablet locations and before invoking GetLockStatus RPC. Currently the flag is "
                 "being used to test pg_locks behavior when split happens after fetching involved "
                 "tablet(s) locations.");

DEFINE_RUNTIME_uint32(ysql_oid_cache_prefetch_size, 256,
    "How many new OIDs the YSQL OID allocator should prefetch at a time from YB-Master.");

DEFINE_test_flag(uint64, ysql_oid_prefetch_adjustment, 0,
                 "Amount to add when prefetch the next batch of OIDs. Never use this flag in "
                 "production environment. In unit test we use this flag to force allocation of "
                 "large Postgres OIDs.");

DEFINE_test_flag(uint64, delay_before_complete_expired_pg_sessions_shutdown_ms, 0,
                 "Inject delay before completing shutdown of expired PG sessions.");

DEFINE_RUNTIME_uint64(ysql_cdc_active_replication_slot_window_ms, 60000,
                      "Determines the window in milliseconds in which if a client has consumed the "
                      "changes of a ReplicationSlot across any tablet, then it is considered to be "
                      "actively used. ReplicationSlots which haven't been used in this interval are"
                      "considered to be inactive.");
TAG_FLAG(ysql_cdc_active_replication_slot_window_ms, advanced);

DEFINE_RUNTIME_int32(check_pg_object_id_allocators_interval_secs, 3600 * 3,
    "Interval at which pg object id allocators are checked for dropped databases.");
TAG_FLAG(check_pg_object_id_allocators_interval_secs, advanced);

DEFINE_NON_RUNTIME_int64(shmem_exchange_idle_timeout_ms, 2000 * yb::kTimeMultiplier,
    "Idle timeout interval in milliseconds used by shared memory exchange thread pool.");

DEFINE_test_flag(bool, pause_get_lock_status, false,
    "Whether tservers should pause before sending GetLockStatus requests.");

DEFINE_RUNTIME_int32(db_history_retention_pin_log_interval_sec, 60,
    "How often a tserver logs the per-database history retention pins held by its "
    "own PG sessions. 0 disables the logging.");

DECLARE_uint64(cdc_intent_retention_ms);
DECLARE_uint64(transaction_heartbeat_usec);
DECLARE_int32(cdc_read_rpc_timeout_ms);
DECLARE_int32(db_history_retention_pin_min_txn_age_sec);
DECLARE_int32(yb_client_admin_operation_timeout_sec);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_auto_analyze_infra);
DECLARE_bool(ysql_yb_enable_advisory_locks);
DECLARE_bool(enable_object_locking_for_table_locks);

DEFINE_NON_RUNTIME_bool(pg_client_session_use_workers, false,
    "Serve PG client sessions with a fixed number of threads (see "
    "pg_client_session_num_workers) and a coroutine for each request, instead of a session lock "
    "and a thread for each session that uses shared memory. Prototype, off by default.");

namespace yb::tserver {
namespace {

// Session methods that run in a thread that may block, while they hold the turn of the session.
// The other session methods are coroutines.
constexpr bool RunsInBlockingThread(std::string_view name) {
#define PG_CLIENT_SESSION_METHOD_CHECK(r, data, method) \
  if (name == BOOST_PP_STRINGIZE(method)) { \
    return true; \
  }
  BOOST_PP_SEQ_FOR_EACH(PG_CLIENT_SESSION_METHOD_CHECK, ~, PG_CLIENT_SESSION_METHODS)
  BOOST_PP_SEQ_FOR_EACH(PG_CLIENT_SESSION_METHOD_CHECK, ~, PG_CLIENT_SESSION_LW_METHODS)
#undef PG_CLIENT_SESSION_METHOD_CHECK
  return name == "ExportTxnSnapshot" || name == "ImportTxnSnapshot";
}

class TxnAssignment {
 public:
  using Watcher = std::shared_ptr<client::YBTransactionPtr>;

  explicit TxnAssignment(rw_spinlock* mutex) : mutex_(*mutex) {}

  void Assign(const Watcher& watcher, IsDDL is_ddl) {
    std::lock_guard lock(mutex_);
    *(is_ddl ? &ddl_ : &plain_) = watcher;
  }

  client::YBTransactionPtr Get() {
    SharedLock lock(mutex_);
    // TODO(kramanathan): Return the DDL txn in preference to the plain txn until GHI #18451 is
    // resolved.
    auto ddl = ddl_.lock();
    if (ddl) {
      return *ddl;
    }

    auto plain = plain_.lock();
    if (plain) {
      return *plain;
    }

    return nullptr;
  }

 private:
  using WatcherWeak = Watcher::weak_type;

  rw_spinlock& mutex_;
  WatcherWeak plain_;
  WatcherWeak ddl_;
};

class LockablePgClientSession;
using LockablePgClientSessionPtr = std::shared_ptr<LockablePgClientSession>;

auto RequestSequenceNumFromPB(
    const ::yb::tserver::LWPgRequestSequenceNumPB& pb) {
  return PgRequestSequencer::SequenceNum{
      pb.serial_no(),
      pb.has_predecessor_serial_no()
          ? std::optional(pb.predecessor_serial_no().value()) : std::nullopt};
}

class LockablePgClientSession {
 private:
  using SharedThisSource = std::shared_ptr<void>;

 public:
  auto id() const { return session_.id(); }
  pid_t pid() const { return session_.pid(); }
  Status CheckSessionTxnNotAborted() const { return session_.CheckSessionTxnNotAborted(); }
  PgOid TEST_database_oid() const { return session_.TEST_database_oid(); }

  template <class... Args>
  explicit LockablePgClientSession(
      CoarseDuration lifetime, SharedThisSource shared_this_source, rpc::Messenger& messenger,
      Args&&... args)
      : shared_this_{SharedField(shared_this_source, this)},
        messenger_(messenger),
        guard_state_{mutex_, [this](auto arg) { OnBeforeReleasingSessionLock(arg); }},
        session_(std::move(shared_this_source), messenger.scheduler(), std::forward<Args>(args)...),
        lifetime_(lifetime), expiration_(NewExpiration()),
        request_sequencer_{lifetime, PgRequestSequencer::LogPrefix{session_.id()}} {}

  // Gives the session to a worker, see pg_session_worker.h. Should be called before the session is
  // used. After it the lock and the request sequencer of this class are not used.
  void AssignWorker(PgSessionWorkerPool& pool) {
    queue_ = std::make_unique<PgSessionQueue>(
        id(), pool.ForSession(id()), pool.blocking_pool(), lifetime_);
    session_.SetQueue(*queue_);
  }

  [[nodiscard]] PgSessionQueue* queue() { return queue_.get(); }
  [[nodiscard]] PgClientSession& session() { return session_; }

  // Same as StartExchange, but the worker of the session listens to the exchange.
  Status StartWorkerExchange(const std::string& instance_id) {
    auto shared_mem_manager = VERIFY_RESULT(PgSessionSharedMemoryManager::Make(
        instance_id, id(), Create::kTrue));
    auto& worker = queue_->worker();
    const auto slot = worker.AllocateSlot([this] { HandleSharedRequest(); });
    SCHECK(slot, ServiceUnavailable, "Too many sessions for shared memory");
    shared_mem_manager.UseDoorbell({.worker_index = worker.index(), .slot = *slot});
    shared_mem_manager_ = std::move(shared_mem_manager);
    session_.SetupSharedData({
        .object_lock = shared_mem_manager_.object_locking_data(),
        .oldest_read_point_serial_no = *shared_mem_manager_.OldestReadPointSerialNoPtr(),
    });
    doorbell_slot_ = slot;
    return Status::OK();
  }

  Status StartExchange(const std::string& instance_id, YBThreadPool& thread_pool) {
    shared_mem_manager_ = VERIFY_RESULT(PgSessionSharedMemoryManager::Make(
        instance_id, id(), Create::kTrue));
    session_.SetupSharedData({
        .object_lock = shared_mem_manager_.object_locking_data(),
        .oldest_read_point_serial_no = *shared_mem_manager_.OldestReadPointSerialNoPtr(),
    });
    exchange_runnable_ = std::make_shared<SharedExchangeRunnable>(
        shared_mem_manager_.exchange(), shared_mem_manager_.session_id(),
        [this](size_t size) {
          Touch();
          // Destroyed after the guard, so it runs the read without the session lock, and other
          // requests of the session do not wait for the read.
          std::optional<rpc::DeferredLocalCall> local_call;
          if (FLAGS_pg_client_run_local_reads_on_session_thread) {
            local_call.emplace();
          }
          auto guard = Guard();
          session_.ProcessSharedRequest(
              size, &exchange_runnable_->exchange(),
              make_lw_function(
                  [this, &guard](
                      const ::yb::tserver::LWPgRequestSequenceNumPB& request_seq_num,
                      CoarseTimePoint deadline) {
                    return this->RegisterRequestForProcessing(
                        guard, RequestSequenceNumFromPB(request_seq_num), deadline);
                  }));
        });
    auto status = exchange_runnable_->Start(thread_pool);
    if (!status.ok()) {
      exchange_runnable_.reset();
    }
    return status;
  }

  void StartShutdown(bool pg_service_shutting_down) {
    if (queue_) {
      StartWorkerShutdown(pg_service_shutting_down);
      return;
    }
    if (pg_service_shutting_down) {
      // Service is going down. Drain synchronously: the messenger thread pool
      // is about to shut down, so a deferred drain may never run, leaving
      // parked InboundCall references that prevent the reactor from exiting.
      // mutex_ is normally uncontended on this path.
      std::lock_guard lock(mutex_);
      request_sequencer_.Shutdown();
    } else {
      // Session expired (e.g., backend killed). An in-flight Perform RPC
      // (e.g., slow BackfillIndex) may hold mutex_ for an unbounded time.
      // Defer the drain to the messenger thread pool so session_.StartShutdown()
      // which aborts the session's transactions is not gated on that RPC.
      messenger_.ThreadPool().EnqueueFunctor([shared_this = shared_this_] {
        auto obj = shared_this.lock();
        if (!obj) {
          return;
        }
        std::lock_guard lock(obj->mutex_);
        obj->request_sequencer_.Shutdown();
      });
    }
    if (exchange_runnable_) {
      exchange_runnable_->StartShutdown();
    }
    session_.StartShutdown(pg_service_shutting_down);
  }

  bool ReadyToShutdown() const {
    if (queue_) {
      return queue_->closed() && queue_->Idle() && session_.ReadyToShutdown();
    }
    return (!exchange_runnable_ || exchange_runnable_->ReadyToShutdown()) &&
           session_.ReadyToShutdown();
  }

  void CompleteShutdown() {
    if (exchange_runnable_) {
      exchange_runnable_->CompleteShutdown();
    }
    session_.CompleteShutdown();
  }

  CoarseTimePoint expiration() const {
    return expiration_.load(std::memory_order_acquire);
  }

  // Returns the read-time pin this session holds, used by GetDatabasePins.
  //
  // First performs an atomic check if there is a non zero serial number published by PG's snapshot
  // manager. If not, immediately reset the pins and return an invalid pin to prevent idle
  // transactions from holding off compaction.
  // Otherwise, attempt to (best-effort) refresh the pin from the PG serial number published in
  // SHMEM. Since GetDatabasePins is called from the heartbeat, we cannot afford to busy wait for
  // the session lock.
  // The perform RPC guarantees to refresh the pin from the PG serial number, so the pin will be
  // updated within a reasonable window as long as the transaction is active.
  PgClientSessionDbHistoryRetentionPin GetDbHistoryRetentionPin() {
    if (queue_) {
      // The pin returned now does not include this refresh, the next heartbeat will have it.
      if (!session_.ClearNonPublishedOldestReadPointSerial()) {
        queue_->worker().Post([shared_this = shared_this_] {
          if (auto obj = shared_this.lock(); obj) {
            RefreshPin(obj);
          }
        });
      }
      return session_.GetDbHistoryRetentionPin();
    }
    if (!session_.ClearNonPublishedOldestReadPointSerial()) {
      std::unique_lock lock(mutex_, std::try_to_lock);
      if (lock.owns_lock()) {
        session_.RefreshHistoryRetentionPinFromSharedMemory();
      }
    }
    return session_.GetDbHistoryRetentionPin();
  }

  void SetExpiration(CoarseTimePoint value) {
    expiration_.store(value, std::memory_order_release);
  }

  void Touch() {
    auto new_expiration = NewExpiration();
    auto old_expiration = expiration_.load(std::memory_order_acquire);
    while (new_expiration > old_expiration) {
      if (expiration_.compare_exchange_weak(
          old_expiration, new_expiration, std::memory_order_acq_rel)) {
        break;
      }
    }
  }

  void Heartbeat() {
    if (!queue_ && request_sequencer_.IsProcessingRequiredRegularCheck()) {
      TriggerDeferredProcessPendingRequests();
    }
  }

 private:
  friend class SessionAccessor;

  // Worker thread.
  void HandleSharedRequest() {
    auto& exchange = shared_mem_manager_.exchange();
    const auto size = exchange.TryPoll();
    if (!size.ok()) {
      // The exchange was stopped after the backend rang.
      VLOG(1) << "No request in exchange of session " << id() << ": " << size.status();
      return;
    }
    Touch();
    session_.RunSharedRequest(*size, &exchange);
  }

  static PgSessionCoroutine RefreshPin(LockablePgClientSessionPtr self) {
    const auto request = self->queue_->TrackRequest();
    auto turn = co_await self->queue_->Turn();
    if (turn.ok()) {
      self->session_.RefreshHistoryRetentionPinFromSharedMemory();
    }
  }

  void StartWorkerShutdown(bool pg_service_shutting_down) {
    if (doorbell_slot_) {
      shared_mem_manager_.exchange().SignalStop();
    }
    // Not in a turn, for the same reason that StartShutdown does not take the lock: a request that
    // blocks can hold the turn for a long time, maybe because of the locks that are released here.
    session_.StartShutdown(pg_service_shutting_down);
    queue_->Close([this] {
      if (doorbell_slot_) {
        queue_->worker().FreeSlot(*doorbell_slot_);
      }
    });
  }

  void OnBeforeReleasingSessionLock(PgSessionGuardState::IsCrossThreadLock is_cross_thread) {
    if (!is_cross_thread) {
      ProcessPendingRequests();
    } else if (request_sequencer_.IsProcessingRequired()) {
      TriggerDeferredProcessPendingRequests();
    }
  }

  void ProcessPendingRequests() {
    request_sequencer_.ProcessPending(session_);
  }

  void HandleDeferredProcessPendingRequests() {
    // It is not critical to skip the call of ProcessPendingRequests() because of the following:
    // - In case session is locked with the guard object, the ProcessPendingRequests() will be
    //   called before from guard destructor
    // - The case when session's mutex is locked only is rare and this kind of lock time is commonly
    //   short
    // - Deferred process pending requests is scheduled periodically
    //
    // Based on the above it is reasonable not to block current thread for too long and let it
    // process other requests.
    DCHECK(process_pending_requests_scheduled_);
    constexpr auto kMaxAttempts = 3;
    constexpr auto kDelayBetweenAttempts = 50ms;
    auto attempt = 0;
    // TODO(dmitry): Consider using std::timed_mutex instead of std::mutex to avoid
    //               waiting in a loop
    while (true) {
      if (auto guard = TryGuard(); guard.OwnsLock()) {
        // Guard's destructor calls ProcessPendingRequests(), no need to call it explicitly.
        break;
      }
      if (++attempt >= kMaxAttempts) {
        break;
      }
      std::this_thread::sleep_for(kDelayBetweenAttempts);
    }
    process_pending_requests_scheduled_.store(false, std::memory_order_release);
  }

  void TriggerDeferredProcessPendingRequests() {
    auto expected = false;
    if (!process_pending_requests_scheduled_.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
        return;
    }

    auto functor = [shared_this = shared_this_] {
      if (auto obj = shared_this.lock(); obj) {
        obj->HandleDeferredProcessPendingRequests();
      }
    };

    if (!messenger_.ThreadPool().EnqueueFunctor(std::move(functor))) {
      process_pending_requests_scheduled_.store(false, std::memory_order_release);
    }
  }

  [[nodiscard]] PgSessionGuard Guard() {
    return DoGuard();
  }

  [[nodiscard]] PgSessionGuard TryGuard() {
    return DoGuard(std::try_to_lock);
  }

  template<class... Args>
  [[nodiscard]] PgSessionGuard DoGuard(Args&&... args) {
    return PgSessionGuard{
        SharedField(shared_this_.lock(), &guard_state_), std::forward<Args>(args)...};
  }

  Status RegisterRequestForProcessing(
      PgSessionGuard& guard, PgRequestSequencer::SequenceNum request_serial_no,
      CoarseTimePoint deadline) {
    return request_sequencer_.RegisterForProcessing(request_serial_no, guard, deadline);
  }

  CoarseTimePoint NewExpiration() const {
    return CoarseMonoClock::now() + lifetime_;
  }

  const std::weak_ptr<LockablePgClientSession> shared_this_;
  rpc::Messenger& messenger_;
  std::mutex mutex_;
  PgSessionGuardState guard_state_;
  PgSessionSharedMemoryManager shared_mem_manager_;
  PgClientSession session_;
  std::shared_ptr<SharedExchangeRunnable> exchange_runnable_;
  const CoarseDuration lifetime_;
  std::atomic<CoarseTimePoint> expiration_;

  PgRequestSequencer request_sequencer_;
  std::atomic<bool> process_pending_requests_scheduled_{false};

  std::unique_ptr<PgSessionQueue> queue_;
  std::optional<size_t> doorbell_slot_;
};

using TransactionBuilder = std::function<
    client::YBTransactionPtr(
        TxnAssignment* dest, IsDDL, TransactionFullLocality, CoarseTimePoint,
        client::ForceCreateTransaction)>;

class SessionInfo : public ClientSession {
 private:
  class PrivateTag {};

 public:
  SessionInfo(rw_spinlock& txn_assignment_mutex, PrivateTag)
      : txn_assignment_(&txn_assignment_mutex) {}

  LockablePgClientSession& session() { return *session_; }

  TxnAssignment& txn_assignment() { return txn_assignment_; }

  // ClientSession implementation forwards to the wrapped session, which owns the expiration
  // state because its shared memory exchange path updates it directly.
  uint64_t id() const override { return session_->id(); }
  CoarseTimePoint expiration() const override { return session_->expiration(); }
  void Touch() override { session_->Touch(); }
  void SetExpiration(CoarseTimePoint value) override { session_->SetExpiration(value); }
  void StartShutdown(bool service_shutting_down) override {
    session_->StartShutdown(service_shutting_down);
  }
  bool ReadyToShutdown() const override { return session_->ReadyToShutdown(); }
  void CompleteShutdown() override { session_->CompleteShutdown(); }

  template <class... Args>
  static auto Make(
      rw_spinlock& txn_assignment_mutex, CoarseDuration lifetime, const TransactionBuilder& builder,
      rpc::Messenger& messenger, Args&&... args) {
    auto session_info = std::make_shared<SessionInfo>(txn_assignment_mutex, PrivateTag{});
    session_info->session_.emplace(
        lifetime,
        session_info,
        messenger,
        [&builder, txn_assignment = &session_info->txn_assignment_](auto&&... builder_args) {
          return builder(txn_assignment, std::forward<decltype(builder_args)>(builder_args)...);
        },
        std::forward<Args>(args)...);
    return session_info;
  }

 private:
  TxnAssignment txn_assignment_;
  std::optional<LockablePgClientSession> session_;
};

void AddTransactionInfo(
    PgGetActiveTransactionListResponsePB* out, SessionInfo* src) {
  auto txn = src->txn_assignment().Get();
  if (txn) {
    auto& entry = *out->add_entries();
    entry.set_session_id(src->id());
    txn->id().AsSlice().CopyToBuffer(entry.mutable_txn_id());
  }
}

using LockInfoWithCounter = std::pair<ObjectLockInfoPB, size_t>;
using SessionInfoPtr = std::shared_ptr<SessionInfo>;
using RemoteTabletServerPtr = std::shared_ptr<client::internal::RemoteTabletServer>;
using client::internal::RemoteTabletPtr;
using OldTxnsRespPtr = std::shared_ptr<tserver::GetOldTransactionsResponsePB>;
using OldSingleShardWaitersRespPtr = std::shared_ptr<tserver::GetOldSingleShardWaitersResponsePB>;
using OldTransactionMetadataPB = tserver::GetOldTransactionsResponsePB::OldTransactionMetadataPB;
using OldTransactionMetadataPBPtr = std::shared_ptr<OldTransactionMetadataPB>;
using OldSingleShardWaiterMetadataPB =
    tserver::GetOldSingleShardWaitersResponsePB::OldSingleShardWaiterMetadataPB;
using OldSingleShardWaiterMetadataPBPtr = std::shared_ptr<OldSingleShardWaiterMetadataPB>;
using OldTxnsRespPtrVariant = std::variant<OldSingleShardWaitersRespPtr, OldTxnsRespPtr>;
using OldTxnMetadataVariant =
    std::variant<OldSingleShardWaiterMetadataPB, OldTransactionMetadataPB>;
using OldTxnMetadataPtrVariant =
    std::variant<OldSingleShardWaiterMetadataPBPtr, OldTransactionMetadataPBPtr>;

struct OldTxnsRespInfo {
  const TabletId status_tablet_id;
  OldTxnsRespPtrVariant resp_ptr;
};

struct OldTxnMetadataPtrVariantVisitor {
  std::function<void(const OldSingleShardWaiterMetadataPBPtr&)> single_shard_visitor;
  std::function<void(const OldTransactionMetadataPBPtr&)> dist_txn_visitor;
  void operator()(const OldSingleShardWaiterMetadataPBPtr& arg) { single_shard_visitor(arg); }
  void operator()(const OldTransactionMetadataPBPtr& arg) { dist_txn_visitor(arg); }
  void operator()(auto&& arg) {
    LOG(DFATAL) << "Unsupported type passed for OldTxnMetadataPtrVariantVisitor";
  }
};

std::optional<OldTxnMetadataPtrVariant> MakeSharedOldTxnMetadataVariant(
    OldTxnMetadataVariant&& txn_meta_variant,
    const std::unordered_set<TransactionId>& object_lock_txn_ids) {
  OldTxnMetadataPtrVariant shared_txn_meta;
  if (auto txn_meta_pb_ptr = std::get_if<OldTransactionMetadataPB>(&txn_meta_variant)) {
    if (txn_meta_pb_ptr->tablets().empty()) {
      auto txn_id_or_status = FullyDecodeTransactionId(txn_meta_pb_ptr->transaction_id());
      if (!txn_id_or_status.ok()) {
        LOG(WARNING) << "Failed to decode txn id: " << txn_id_or_status.status();
        return std::nullopt;
      }
      if (object_lock_txn_ids.find(*txn_id_or_status) == object_lock_txn_ids.end()) {
        return std::nullopt;
      }
    }
    shared_txn_meta = std::make_shared<OldTransactionMetadataPB>(std::move(*txn_meta_pb_ptr));
  } else {
    auto meta_pb_ptr = std::get_if<OldSingleShardWaiterMetadataPB>(&txn_meta_variant);
    shared_txn_meta = std::make_shared<OldSingleShardWaiterMetadataPB>(std::move(*meta_pb_ptr));
  }
  return shared_txn_meta;
}

bool ShouldUseSecondarySpace(
    const TserverXClusterContextIf* xcluster_context, const NamespaceId& namespace_id) {
  // We use the secondary space when allocating on the target universe under xCluster automatic
  // mode.  We only care at the moment about allocations done by TServers on the behalf of Postgres
  // because the only allocations done by masters on behalf of Postgres processes are part of the
  // YSQL major upgrade, which currently does not allocate any OIDs of kinds that can cause
  // collisions for xCluster preserved OIDs.
  //
  // TODO(#26018): Make allocations done by master (that is, when this function is running in a
  // master process) also use the secondary space when allocating on the target universe under
  // xCluster automatic mode.
  return xcluster_context && xcluster_context->IsTargetAndInAutomaticMode(namespace_id);
}

template <class Extractor>
class ApplyToValue {
 public:
  using result_type = typename Extractor::result_type;

  template <class T>
  auto operator()(const T& t) const {
    return extractor_(t.value());
  }

 private:
  Extractor extractor_;
};

class PgClientSessionLocker {
 public:
  PgClientSessionLocker(std::shared_ptr<PgClientSession>&& session, PgSessionGuard&& guard)
      : session_(std::move(session)), guard_(std::move(guard)) {}

  [[nodiscard]] PgClientSession* operator->() const { return session_.get(); }

  [[nodiscard]] PgSessionGuard& guard() { return guard_; }

 private:
  std::shared_ptr<PgClientSession> session_;
  PgSessionGuard guard_;
};

class SessionAccessor {
 public:
  std::optional<PgClientSessionLocker> GetSessionNoWait() {
    DEBUG_ONLY(DCHECK(DEBUG_IsValid()));
    return request_serial_no_ ? std::nullopt : std::optional(MakeSession());
  }

  Result<PgClientSessionLocker> GetSession(CoarseTimePoint deadline) {
    DEBUG_ONLY(DCHECK(DEBUG_IsValid()));
    if (request_serial_no_) {
      RETURN_NOT_OK(lockable_->request_sequencer_.RegisterForProcessing(
          *request_serial_no_, guard_, deadline));
    }
    return MakeSession();
  }

  Status Enqueue(PgRequestSequencer::Executor&& executor, CoarseTimePoint deadline) {
    DEBUG_ONLY(DCHECK(DEBUG_IsValid()));
    DCHECK(request_serial_no_.has_value());
    return std::exchange(lockable_, {})->request_sequencer_.Enqueue(
        *request_serial_no_, std::move(executor), deadline);
  }

  static Result<SessionAccessor> Make(
      LockablePgClientSessionPtr&& lockable,
      std::optional<PgRequestSequencer::SequenceNum> request_serial_no) {
    if (auto* queue = lockable->queue(); queue) {
      RSTATUS_DCHECK(
          !request_serial_no && PgSessionQueue::CurrentBlocking() == queue, IllegalState,
          "Session of a worker is used without its turn");
      return SessionAccessor(std::move(lockable), PgSessionGuard(), std::nullopt);
    }
    auto guard = lockable->Guard();
    if (request_serial_no &&
        VERIFY_RESULT(lockable->request_sequencer_.TryRegisterForProcessing(*request_serial_no))) {
      request_serial_no.reset();
    }
    return SessionAccessor(std::move(lockable), std::move(guard), request_serial_no);
  }

 private:
  explicit SessionAccessor(
      LockablePgClientSessionPtr&& lockable, PgSessionGuard&& guard,
      std::optional<PgRequestSequencer::SequenceNum> request_serial_no)
      : lockable_(std::move(lockable)), guard_(std::move(guard)),
        request_serial_no_(request_serial_no) {
  }

  PgClientSessionLocker MakeSession() {
    DEBUG_ONLY(DCHECK(DEBUG_IsValid()));
    auto lockable = std::exchange(lockable_, {});
    auto* session = &lockable->session_;
    return {SharedField(std::move(lockable), session), std::move(guard_)};
  }

  DEBUG_ONLY([[nodiscard]] bool DEBUG_IsValid() const { return lockable_ != nullptr; });

  LockablePgClientSessionPtr lockable_;
  PgSessionGuard guard_;
  std::optional<PgRequestSequencer::SequenceNum> request_serial_no_;
};


class SessionProvider {
 public:
  virtual ~SessionProvider() = default;
  virtual Result<SessionAccessor> GetSessionAccessor(
      uint64_t session_id, std::optional<PgRequestSequencer::SequenceNum> request_serial_no) = 0;
};

class PerformQuery : public std::enable_shared_from_this<PerformQuery>,
                     public PgTablesQueryListener {
 public:
  using ContextHolder = rpc::TypedPBRpcContextHolder<
      PgPerformRequestMsg, PgPerformResponseMsg, rpc::RpcCallLWParamsImpl>;

  PerformQuery(
      SessionProvider& provider, ContextHolder&& context)
      : provider_(provider), context_(std::move(context)),
        wait_state_ptr_(ash::WaitStateInfo::CurrentWaitState()) {
  }

  void Ready(PgTablesQueryResult&& tables) override {
    tables_ = std::move(tables);
    ADOPT_WAIT_STATE(wait_state_ptr_);
    SCOPED_WAIT_STATUS(OnCpu_Active);
    RespondIfError(DoReady());
  }

 private:
  auto& req() { return context_.req(); }

  auto& resp() { return context_.resp(); }

  Status DoReady() {
    auto accessor = VERIFY_RESULT(provider_.GetSessionAccessor(
        req().session_id(), RequestSequenceNumFromPB(req().sequence_num())));
    if (auto session = accessor.GetSessionNoWait(); !session) {
      RETURN_NOT_OK(accessor.Enqueue(
          [self = shared_from_this()](Result<PgClientSession&> session) {
            if (!self->RespondIfError(ResultToStatus(session))) {
              self->DoPerform(*session);
            }
          }, context_.context().GetClientDeadline()));
    } else {
      DoPerform(*(*session).operator->());
    }
    return Status::OK();
  }

  bool RespondIfError(const Status& status) {
    if (status.ok()) {
      return false;
    }
    Respond(status, &resp(), &context_.context());
    return true;
  }

  void DoPerform(PgClientSession& session) {
    session.Perform(req(), resp(), std::move(context_.context()), tables_);
  }

  SessionProvider& provider_;
  ContextHolder context_;
  PgTablesQueryResult tables_;

  // kept here in case the task is scheduled in another thread.
  const ash::WaitStateInfoPtr wait_state_ptr_;
};

class OpenTableQuery : public OpenTableQueryBase<PgOpenTableRequestPB, PgOpenTableResponsePB> {
 public:
  using OpenTableQueryBase::OpenTableQueryBase;

 private:
  void Fill(const PgTablesQueryResult::TableInfo& info, PgOpenTableResponsePB* resp) override {
    GetTablePartitionList(*info.table, resp->mutable_partitions());
  }
};

[[nodiscard]] bool IsPIDExists(pid_t pid) {
  return !(getsid(pid) == -1 && errno == ESRCH);
}

}  // namespace

class PgClientServiceImpl::Impl : public SessionProvider, public SessionRegistryContext {
 public:
  explicit Impl(
      std::reference_wrapper<const TabletServerIf> tablet_server,
      const std::shared_future<client::YBClient*>& client_future,
      const scoped_refptr<ClockBase>& clock,
      TransactionManagerProvider transaction_manager_provider,
      TransactionPoolProvider transaction_pool_provider, rpc::Messenger* messenger,
      const TserverXClusterContextIf* xcluster_context,
      PgMutationCounter* pg_node_level_mutation_counter, MetricEntity* metric_entity,
      const MemTrackerPtr& parent_mem_tracker, const std::string& permanent_uuid,
      const server::ServerBaseOptions& tablet_server_opts)
      : tablet_server_(tablet_server.get()),
        client_future_(client_future),
        clock_(clock),
        transaction_manager_provider_(std::move(transaction_manager_provider)),
        transaction_pool_provider_(std::move(transaction_pool_provider)),
        messenger_(*messenger),
        table_cache_(client_future_, messenger_.ThreadPool()),
        db_cache_(client_future_),
        check_object_id_allocators_("check_object_id_allocators", &messenger->scheduler()),
        response_cache_(
            parent_mem_tracker, metric_entity,
            [this](PgResponseCache::KeyGroup key_group, uint64_t catalog_version) {
              // The key group is the database oid the prefetch was cached for.
              const_cast<TabletServerIf&>(tablet_server_)
                  .SetYsqlDbLastPrefetchedCatalogVersion(key_group, catalog_version);
            }),
        instance_id_(permanent_uuid),
        shared_mem_pool_(parent_mem_tracker, instance_id_),
        transaction_builder_([this](auto&&... args) {
          return BuildTransaction(std::forward<decltype(args)>(args)...);
        }),
        advisory_locks_table_(client_future_),
        session_context_{
            .xcluster_context = xcluster_context,
            .advisory_locks_table = advisory_locks_table_,
            .pg_node_level_mutation_counter = pg_node_level_mutation_counter,
            .clock = clock_,
            .table_cache = table_cache_,
            .response_cache = response_cache_,
            .sequence_cache = sequence_cache_,
            .shared_mem_pool = shared_mem_pool_,
            .metrics = PgClientSessionMetrics{metric_entity},
            .instance_uuid = instance_id_,
            .lock_owner_registry = tablet_server_.ObjectLockSharedStateManager()
                                       ? &tablet_server_.ObjectLockSharedStateManager()->registry()
                                       : nullptr,
            .transaction_manager_provider = transaction_manager_provider_,
            .tablet_server = tablet_server_,
#ifdef __linux__
            .cgroup_manager = tablet_server_.cgroup_manager(),
#endif
            .TEST_mock_service = nullptr,
        },
        session_registry_(&messenger->scheduler(), this),
        cdc_state_table_(client_future_),
        txn_snapshot_manager_(
            instance_id_,
            [this](const auto& ts_uuid) -> Result<std::shared_ptr<TabletServerServiceProxy>> {
              auto servers = VERIFY_RESULT(tablet_server_.GetRemoteTabletServers({ts_uuid}));
              SCHECK_EQ(servers.size(), 1, NotFound, "Failed to find single ts");
              auto& ts = *servers.front();
              RETURN_NOT_OK(ts.InitProxy(&client()));
              return ts.proxy();
            }) {
    DCHECK(!permanent_uuid.empty());
    ScheduleCheckObjectIdAllocators();
    if (FLAGS_pg_client_use_shared_memory) {
      WARN_NOT_OK(PgSessionSharedMemoryManager::Cleanup(instance_id_),
                  "Cleanup shared memory failed");
    }
    if (FLAGS_pg_client_session_use_workers) {
      session_workers_ = CHECK_RESULT(PgSessionWorkerPool::Create(instance_id_));
    }
    shared_mem_pool_.Start(messenger->scheduler());
  }

  void Shutdown() {
    if (!session_registry_.Shutdown()) {
      return;
    }
    cdc_state_table_.reset();
    check_object_id_allocators_.Shutdown();
    if (exchange_thread_pool_) {
      exchange_thread_pool_->Shutdown();
    }
    if (session_workers_) {
      session_workers_->Shutdown();
    }
  }

  ~Impl() override {
    Shutdown();
  }

  uint64_t lease_epoch() {
    auto maybe_lease_info = tablet_server_.GetYSQLLeaseInfo();
    if (maybe_lease_info.ok()) {
      return maybe_lease_info->lease_epoch;
    }
    return 0;
  }

  Status Heartbeat(
      const PgHeartbeatRequestPB& req, PgHeartbeatResponsePB* resp, rpc::RpcContext* context) {
    if (req.session_id() == std::numeric_limits<uint64_t>::max()) {
      return Status::OK();
    }

    if (req.session_id()) {
      VERIFY_RESULT(DoGetSession(req.session_id()))->Heartbeat();
      return Status::OK();
    }

    auto session_id = session_registry_.NewSessionId();
    auto session_info = SessionInfo::Make(
        txns_assignment_mutexes_[session_id % txns_assignment_mutexes_.size()],
        FLAGS_pg_client_session_expiration_ms * 1ms, transaction_builder_, messenger_, client(),
        session_context_, session_id, req.pid(), lease_epoch(),
        tablet_server_.ts_local_lock_manager(), tablet_server_.AllocateObjectLockSharedState());
    resp->set_session_id(session_id);
    if (const auto v = tablet_server_.cluster_config_version(); req.cluster_config_version() < v) {
      auto &cluster_config_pb = *resp->mutable_cluster_config();
      cluster_config_pb.set_version(v);
      *cluster_config_pb.mutable_replication_info() = tablet_server_.GetClusterReplicationInfo();
    }
    if (session_workers_) {
      session_info->session().AssignWorker(*session_workers_);
      if (FLAGS_pg_client_use_shared_memory) {
        const auto status = session_info->session().StartWorkerExchange(instance_id_);
        if (status.ok()) {
          resp->set_instance_id(instance_id_);
        } else {
          LOG(WARNING) << "Failed to start exchange for " << session_id << ": " << status;
        }
      }
    } else if (FLAGS_pg_client_use_shared_memory) {
      std::call_once(exchange_thread_pool_once_flag_, [this] {
        exchange_thread_pool_ = std::make_unique<YBThreadPool>(ThreadPoolOptions {
          .name = "shmem_exchange",
          .max_workers = ThreadPoolOptions::kUnlimitedWorkersWithoutQueue,
          .min_workers = 1,
          .idle_timeout = MonoDelta::FromMilliseconds(FLAGS_shmem_exchange_idle_timeout_ms),
        });
      });
      auto status = session_info->session().StartExchange(instance_id_, *exchange_thread_pool_);
      if (status.ok()) {
        resp->set_instance_id(instance_id_);
      } else {
        LOG(WARNING) << "Failed to start exchange for " << session_id << ": " << status;
      }
    }

    context->ListenConnectionShutdown([this, session_id, pid = req.pid()] {
      constexpr auto kCheckTimeout = 1000ms * kTimeMultiplier;
      ScheduleCheckSessionShutdown(pid, session_id, CoarseMonoClock::Now() + kCheckTimeout);
    });

    return session_registry_.Insert(std::move(session_info));
  }

  void ScheduleCheckSessionShutdown(pid_t pid, int64_t session_id, CoarseTimePoint deadline) {
    messenger_.scheduler().Schedule([this, session_id, pid, deadline](const Status& status) {
      if (status.ok()) {
        CheckSessionShutdown(pid, session_id, deadline);
      }
    }, RegularBuildVsSanitizers(50ms, 500ms));
  }

  void CheckSessionShutdown(pid_t pid, int64_t session_id, CoarseTimePoint deadline) {
    if (!IsPIDExists(pid)) {
      session_registry_.Expire(session_id);
    } else if (deadline > CoarseMonoClock::Now()) {
      ScheduleCheckSessionShutdown(pid, session_id, deadline);
    }
  }

  void OpenTable(
      const PgOpenTableRequestPB& req, PgOpenTableResponsePB* resp, rpc::RpcContext context) {
    PgTableCacheGetOptions options = {
      .reopen = req.reopen(),
      .min_ysql_catalog_version = req.ysql_catalog_version(),
      .include_hidden = master::IncludeHidden(req.include_hidden()),
    };
    auto query = std::make_shared<OpenTableQuery>(
        MakeTypedPBRpcContextHolder(req, resp, std::move(context)));
    table_cache_.GetTables(std::span(&req.table_id(), 1), query, options);
  }

  Status GetTablePartitionList(
      const PgGetTablePartitionListRequestPB& req,
      PgGetTablePartitionListResponsePB* resp,
      rpc::RpcContext* context) {
    const auto table = VERIFY_RESULT(table_cache_.Get(req.table_id()));
    tserver::GetTablePartitionList(*table, resp->mutable_partitions());
    return Status::OK();
  }

  Status GetDatabaseInfo(
      const PgGetDatabaseInfoRequestPB& req, PgGetDatabaseInfoResponsePB* resp,
      rpc::RpcContext* context) {
    return client().GetNamespaceInfo(GetPgsqlNamespaceId(req.oid()), resp->mutable_info());
  }

  void IsDatabaseColocated(
      const PgIsDatabaseColocatedRequestPB& req, PgIsDatabaseColocatedResponsePB* resp,
      rpc::RpcContext context) {
    db_cache_.GetColocationInfo(
        req.database_oid(),
        [resp, context = std::make_shared<rpc::RpcContext>(std::move(context))](
            Result<PgDbCache::ColocationInfo> info) {
          if (info.ok()) {
            resp->set_colocated(info->colocated);
            resp->set_legacy_colocated_database(info->legacy_colocated_database);
          }
          Respond(ResultToStatus(info), resp, context.get());
        });
  }

  Result<PgPollVectorIndexReadyResponsePB> PollVectorIndexReady(
      const PgPollVectorIndexReadyRequestPB& req, CoarseTimePoint deadline) {
    // TODO(vector_index) Move method implementation to the place where actual polling could be
    // implemented.
    VLOG_WITH_FUNC(1) << "Table id: " << req.table_id();
    // Stops waiting for the index after kMaxPollTime, so the caller checks for postgres interrupts
    // between calls instead of noticing a cancelled CREATE INDEX only at the RPC deadline. Only the
    // wait between checks is capped, since a lookup that times out fails the CREATE INDEX.
    constexpr auto kMaxPollTime = 1s;
    const auto poll_deadline = std::min(deadline, CoarseMonoClock::Now() + kMaxPollTime);
    auto& client = this->client();
    bool ready = false;
    for (;;) {
      VLOG_WITH_FUNC(2) << "Checking vector index " << req.table_id();
      auto table = VERIFY_RESULT(client.OpenTable(req.table_id()));
      auto lookup_result = client.LookupAllTabletsFuture(table, deadline).get();
      while (!lookup_result.ok() &&
              client::ClientError(lookup_result.status()) ==
                client::ClientErrorCode::kTablePartitionListIsStale) {
        VLOG_WITH_FUNC(2) << "Retrying stale table partition lookup: " << lookup_result.status();

        auto wait_time = 100ms;
        if (CoarseMonoClock::Now() + wait_time * 2 > deadline) {
          break;
        }
        std::this_thread::sleep_for(wait_time);
        table->MarkPartitionsAsStale();
        lookup_result = client.LookupAllTabletsFuture(table, deadline).get();
      }

      if (!lookup_result.ok()) {
        VLOG_WITH_FUNC(2) << "Lookup failed: " << lookup_result.status();
        return MoveStatus(std::move(lookup_result));
      }

      auto tablets = *lookup_result;
      VLOG_WITH_FUNC(2) << "num tablets: " << tablets.size();
      TEST_SYNC_POINT_CALLBACK("PgClientService::PollVectorIndexReady:TabletsLookedUp", &tablets);

      ready = true;
      for (const auto& tablet : tablets) {
        auto* leader = tablet->LeaderTServer(client::internal::MarkStaleOnFailure::kTrue);
        if (!leader) {
          VLOG_WITH_FUNC(4) << "No leader for " << tablet->tablet_id();
          ready = false;
          break;
        }
        auto proxy = leader->ObtainProxy(client);
        tserver::GetTabletStatusRequestPB status_req;
        tserver::GetTabletStatusResponsePB status_resp;
        status_req.set_tablet_id(tablet->tablet_id());
        rpc::RpcController controller;
        controller.set_deadline(deadline);
        auto status = leader->proxy()->GetTabletStatus(status_req, &status_resp, &controller);
        if (status.ok() && status_resp.has_error()) {
          status = StatusFromPB(status_resp.error().status());
        }
        if (!status.ok()) {
          LOG_WITH_FUNC(INFO) << "Failed to query tablet " << tablet->tablet_id() << ": " << status;
          // Leader could have moved.
          tablet->MarkStale();
          ready = false;
          break;
        }
        for (const auto& failure : status_resp.tablet_status().vector_index_failed_backfills()) {
          if (failure.table_id() == req.table_id()) {
            return StatusFromPB(failure.status()).CloneAndPrepend(
                Format("Vector index backfill failed on tablet $0", tablet->tablet_id()));
          }
        }
        bool tablet_ready = false;
        VLOG_WITH_FUNC(4)
            << "Finished on " << tablet->tablet_id() << ": "
            << AsString(status_resp.tablet_status().vector_index_finished_backfills());
        for (const auto& table_id : status_resp.tablet_status().vector_index_finished_backfills()) {
          if (table_id == req.table_id()) {
            tablet_ready = true;
            break;
          }
        }
        if (!tablet_ready) {
          ready = false;
          break;
        }
      }
      if (ready) {
        break;
      }
      auto wait_time = 100ms;
      if (CoarseMonoClock::Now() + wait_time * 2 > poll_deadline) {
        break;
      }
      std::this_thread::sleep_for(wait_time);
    }
    LOG_IF_WITH_FUNC(INFO, ready) << "Table id: " << req.table_id() << " ready";
    PgPollVectorIndexReadyResponsePB result;
    result.set_ready(ready);
    return result;
  }

  Status IsInitDbDone(
      const PgIsInitDbDoneRequestPB& req, PgIsInitDbDoneResponsePB* resp,
      rpc::RpcContext* context) {
    HostPort master_leader_host_port = client().GetMasterLeaderAddress();
    auto proxy = std::make_shared<master::MasterAdminProxy>(
        &client().proxy_cache(), master_leader_host_port);
    rpc::RpcController rpc;
    master::IsInitDbDoneRequestPB master_req;
    master::IsInitDbDoneResponsePB master_resp;
    RETURN_NOT_OK(proxy->IsInitDbDone(master_req, &master_resp, &rpc));
    if (master_resp.has_error()) {
      return STATUS_FORMAT(
          RuntimeError,
          "IsInitDbDone RPC response hit error: $0",
          master_resp.error().ShortDebugString());
    }
    if (master_resp.done() && master_resp.has_initdb_error() &&
        !master_resp.initdb_error().empty()) {
      return STATUS_FORMAT(RuntimeError, "initdb failed: $0", master_resp.initdb_error());
    }
    VLOG(1) << "IsInitDbDone response: " << master_resp.ShortDebugString();
    // We return true if initdb finished running, as well as if we know that it created the first
    // table (pg_proc) to make initdb idempotent on upgrades.
    resp->set_done(master_resp.done() || master_resp.pg_proc_exists());
    return Status::OK();
  }

  Status ReserveOids(
      const PgReserveOidsRequestPB& req, PgReserveOidsResponsePB* resp, rpc::RpcContext* context) {
    // This function is only called in initdb mode or when
    // --ysql_enable_pg_per_database_oid_allocator is false.

    auto db_oid = req.database_oid();
    auto namespace_id = GetPgsqlNamespaceId(db_oid);
    bool need_secondary_space =
        ShouldUseSecondarySpace(session_context_.xcluster_context, namespace_id);
    SCHECK(
        !need_secondary_space, NotSupported,
        "--ysql_enable_pg_per_database_oid_allocator cannot be false in universes that are the "
        "target of xCluster automatic-mode replication");

    uint32_t begin_oid, end_oid;
    RETURN_NOT_OK(client().ReservePgsqlOids(
        namespace_id, req.next_oid(), req.count(), /*use_secondary_space=*/false, &begin_oid,
        &end_oid));
    resp->set_begin_oid(begin_oid);
    resp->set_end_oid(end_oid);

    return Status::OK();
  }

  Status GetNewObjectId(
      const PgGetNewObjectIdRequestPB& req, PgGetNewObjectIdResponsePB* resp,
      rpc::RpcContext* context) {
    auto db_oid = req.db_oid();
    auto namespace_id = GetPgsqlNamespaceId(db_oid);
    bool use_secondary_space =
        ShouldUseSecondarySpace(session_context_.xcluster_context, namespace_id);
    std::lock_guard lock(mutex_);
    auto& oid_chunk = reserved_oids_map_[db_oid];
    if (oid_chunk.allocated_from_secondary_space != use_secondary_space) {
      // Flush any previous OIDs we have cached when we switch spaces.
      oid_chunk.oid_count = 0;
      oid_chunk.next_oid =
          use_secondary_space ? kPgFirstSecondarySpaceObjectId : kPgFirstNormalObjectId;
      oid_chunk.allocated_from_secondary_space = use_secondary_space;
      oid_chunk.oid_cache_invalidations_count = 0;
    }
    // The master process has no xCluster context and nothing to invalidate its OID cache.
    const auto* xcluster_context = session_context_.xcluster_context;
    const uint32_t highest_received_invalidations_count =
        xcluster_context ? VERIFY_RESULT_PREPEND(
                               xcluster_context->GetOidCacheInvalidationsCount(),
                               "Cannot allocate a new object identifier")
                         : 0;
    while (oid_chunk.oid_count == 0 ||
           oid_chunk.oid_cache_invalidations_count < highest_received_invalidations_count) {
      // We don't have any valid OIDs left so fetch more.
      const uint32_t next_oid =
          oid_chunk.next_oid + static_cast<uint32_t>(FLAGS_TEST_ysql_oid_prefetch_adjustment);
      uint32_t begin_oid, end_oid, oid_cache_invalidations_count;
      RETURN_NOT_OK(client().ReservePgsqlOids(
          namespace_id, next_oid, FLAGS_ysql_oid_cache_prefetch_size, use_secondary_space,
          &begin_oid, &end_oid, &oid_cache_invalidations_count));
      oid_chunk.next_oid = begin_oid;
      oid_chunk.oid_count = end_oid - begin_oid;
      oid_chunk.oid_cache_invalidations_count = oid_cache_invalidations_count;
      VLOG(1) << "Reserved oids in database: " << db_oid << ", next_oid: " << next_oid
              << ", begin_oid: " << begin_oid << ", end_oid: " << end_oid
              << ", invalidation count: " << oid_cache_invalidations_count;
    }
    uint32_t new_oid = oid_chunk.next_oid;
    oid_chunk.next_oid++;
    oid_chunk.oid_count--;
    resp->set_new_oid(new_oid);
    return Status::OK();
  }

  Status GetCatalogMasterVersion(
      const PgGetCatalogMasterVersionRequestPB& req,
      PgGetCatalogMasterVersionResponsePB* resp,
      rpc::RpcContext* context) {
    uint64_t version;
    RETURN_NOT_OK(client().DEPRECATED_GetYsqlCatalogMasterVersion(&version));
    resp->set_version(version);
    return Status::OK();
  }

  Status GetXClusterRole(
      const PgGetXClusterRoleRequestPB& req, PgGetXClusterRoleResponsePB* resp,
      rpc::RpcContext* context) {
    NamespaceId namespace_id = GetPgsqlNamespaceId(req.db_oid());
    const auto* xcluster_context = session_context_.xcluster_context;
    int32_t role = XClusterNamespaceInfoPB_XClusterRole_UNAVAILABLE;
    if (xcluster_context) {
      role = xcluster_context->GetXClusterRole(namespace_id);
    }
    resp->set_xcluster_role(role);
    return Status::OK();
  }

  Status CreateSequencesDataTable(
      const PgCreateSequencesDataTableRequestPB& req,
      PgCreateSequencesDataTableResponsePB* resp,
      rpc::RpcContext* context) {
    return tserver::CreateSequencesDataTable(&client(), context->GetClientDeadline());
  }

  std::future<Result<OldTxnsRespInfo>> DoGetOldTransactionsForTablet(
      const uint32_t min_txn_age_ms, const uint32_t max_num_txns,
      const RemoteTabletServerPtr& remote_ts, const TabletId& tablet_id) {
    auto req = std::make_shared<tserver::GetOldTransactionsRequestPB>();
    req->set_tablet_id(tablet_id);
    req->set_min_txn_age_ms(min_txn_age_ms);
    req->set_max_num_txns(max_num_txns);

    return MakeFuture<Result<OldTxnsRespInfo>>([&](auto callback) {
      auto resp = std::make_shared<GetOldTransactionsResponsePB>();
      std::shared_ptr<rpc::RpcController> controller = std::make_shared<rpc::RpcController>();
      remote_ts->proxy()->GetOldTransactionsAsync(
          *req.get(), resp.get(), controller.get(),
          [req, callback, controller, resp, remote_ts] {
        auto s = controller->status();
        if (!s.ok()) {
          s = s.CloneAndPrepend(Format(
              "GetOldTransactions request for tablet $0 to tserver $1 failed: ",
              req->tablet_id(), remote_ts->permanent_uuid()));
          return callback(s);
        }
        callback(OldTxnsRespInfo {
          .status_tablet_id = req->tablet_id(),
          .resp_ptr = std::move(resp),
        });
      });
    });
  }

  std::future<Result<OldTxnsRespInfo>> DoGetOldSingleShardWaiters(
      const uint32_t min_txn_age_ms, const uint32_t max_num_txns,
      const RemoteTabletServerPtr& remote_ts) {
    auto req = std::make_shared<tserver::GetOldSingleShardWaitersRequestPB>();
    req->set_min_txn_age_ms(min_txn_age_ms);
    req->set_max_num_txns(max_num_txns);

    return MakeFuture<Result<OldTxnsRespInfo>>([&](auto callback) {
      auto resp = std::make_shared<GetOldSingleShardWaitersResponsePB>();
      std::shared_ptr<rpc::RpcController> controller = std::make_shared<rpc::RpcController>();
      remote_ts->proxy()->GetOldSingleShardWaitersAsync(
          *req.get(), resp.get(), controller.get(),
          [req, callback, controller, resp, remote_ts] {
        auto s = controller->status();
        if (!s.ok()) {
          s = s.CloneAndPrepend(Format(
              "GetOldSingleShardWaiters request to tserver $0 failed: ",
              remote_ts->permanent_uuid()));
          return callback(s);
        }
        callback(OldTxnsRespInfo {
          .status_tablet_id = "",
          .resp_ptr = std::move(resp),
        });
      });
    });
  }

  // Comparator used for maintaining a max heap of old transactions based on their start times.
  struct OldTxnMetadataVariantComparator {
    bool operator()(
        const OldTxnMetadataPtrVariant& lhs, const OldTxnMetadataPtrVariant& rhs) const {
      // Order is reversed so that we pop newer transactions first.
      auto lhs_start_time = get_start_time(lhs);
      auto rhs_start_time = get_start_time(rhs);
      if (lhs_start_time != rhs_start_time) {
        return lhs_start_time < rhs_start_time;
      }
      return get_raw_ptr(lhs) > get_raw_ptr(rhs);
    }

   private:
    void* get_raw_ptr(const OldTxnMetadataPtrVariant& old_txn_meta_ptr_variant) const {
      return std::visit([&](auto&& old_txn_meta_pb_ptr) -> void* {
        return old_txn_meta_pb_ptr.get();
      }, old_txn_meta_ptr_variant);
    }

    uint64_t get_start_time(const OldTxnMetadataPtrVariant& old_txn_meta_ptr_variant) const {
      return std::visit([&](auto&& old_txn_meta_pb_ptr) {
        return old_txn_meta_pb_ptr->start_time();
      }, old_txn_meta_ptr_variant);
    }
  };

  // Fetches location info of involved tablets. On seeing tablet split errors in the response,
  // retries the operation with split child tablet ids. On encountering further tablet split
  // errors, returns a bad status.
  Result<std::vector<RemoteTabletServerPtr>> ReplaceSplitTabletsAndGetLocations(
      GetLockStatusRequestPB* req, int retry_attempt = 0) {
    std::vector<TabletId> tablet_ids;
    tablet_ids.reserve(req->transactions_by_tablet().size());
    for (const auto& [tablet_id, _] : req->transactions_by_tablet()) {
      tablet_ids.push_back(tablet_id);
    }

    auto resp = VERIFY_RESULT(client().GetTabletLocations(tablet_ids));
    auto& txns_by_tablet = *req->mutable_transactions_by_tablet();
    Status combined_status;
    for (const auto& error : resp.errors()) {
      const auto& tablet_id = error.tablet_id();
      auto status = StatusFromPB(error.status());
      auto split_child_ids = SplitChildTabletIdsData(status).value();
      // Return bad status on observing any error types other than tablet split.
      if (split_child_ids.empty()) {
        return status.CloneAndPrepend(Format("GetLocations for tablet $0 failed: ", tablet_id));
      }
      // Replace the split parent tablet entry in GetLockStatusRequestPB with the child tablets ids.
      auto& split_parent_entry = txns_by_tablet[tablet_id];
      const auto& first_child_id = split_child_ids[0];
      txns_by_tablet[first_child_id].mutable_transactions()->
                                     Swap(split_parent_entry.mutable_transactions());
      for (size_t i = 1 ; i < split_child_ids.size() ; i++) {
        txns_by_tablet[split_child_ids[i]].mutable_transactions()->
                                           CopyFrom(txns_by_tablet[first_child_id].transactions());
      }
      txns_by_tablet.erase(tablet_id);
      combined_status = status.CloneAndAppend(combined_status.message());
    }
    if (!resp.errors().empty()) {
      // Re-request location info of updated tablet set if not already in the retry context.
      if (retry_attempt > FLAGS_pg_locks_max_tablet_lookup_retries) {
        return combined_status;
      }
      VLOG(1) << "Retrying tablet location lookup after handling splits "
              << "(attempt " << retry_attempt + 1 << ")";
      AtomicFlagSleepMs(&FLAGS_pg_locks_retry_delay_ms);
      return ReplaceSplitTabletsAndGetLocations(req, ++retry_attempt);
    }

    std::unordered_set<std::string> tserver_uuids;
    for (const auto& tablet_location_pb : resp.tablet_locations()) {
      bool has_leader = false;
      for (const auto& replica : tablet_location_pb.replicas()) {
        if (replica.role() == PeerRole::LEADER) {
          tserver_uuids.insert(replica.ts_info().permanent_uuid());
          has_leader = true;
          break;
        }
      }
      if (!has_leader) {
        if (retry_attempt > FLAGS_pg_locks_max_tablet_lookup_retries) {
          return STATUS(IllegalState, Format(
                        "No leader found for tablet $0 after $1 attempts",
                        tablet_location_pb.tablet_id(), retry_attempt));
        }
        LOG_WITH_FUNC(INFO) << "Tablet " << tablet_location_pb.tablet_id()
                            << " have no leader, retrying (attempt " << retry_attempt + 1 << ")";
        AtomicFlagSleepMs(&FLAGS_pg_locks_retry_delay_ms);
        return ReplaceSplitTabletsAndGetLocations(req, ++retry_attempt);
      }
    }
    return tablet_server_.GetRemoteTabletServers(tserver_uuids);
  }

  Status GetLockStatus(
      const PgGetLockStatusRequestPB& req, PgGetLockStatusResponsePB* resp,
      rpc::RpcContext* context) {
    auto remote_tservers = VERIFY_RESULT(tablet_server_.GetRemoteTabletServers());
    GetLockStatusRequestPB lock_status_req;
    lock_status_req.set_max_txn_locks_per_tablet(req.max_txn_locks_per_tablet());
    if (!req.transaction_id().empty()) {
      // TODO(pglocks): Forward the request to tservers hosting the involved tablets of the txn,
      // as opposed to broadcasting the request to all live tservers.
      // https://github.com/yugabyte/yugabyte-db/issues/17886.
      //
      // GetLockStatusRequestPB supports providing multiple transaction ids, but postgres sends
      // only one transaction id in PgGetLockStatusRequestPB for now.
      // TODO(pglocks): Once we call GetTransactionStatus for involved tablets, ensure we populate
      // aborted_subtxn_set in the GetLockStatusRequests that we send to involved tablets as well.
      //
      // TODO: Support specific transaction id filtering for getting object lock status
      // https://github.com/yugabyte/yugabyte-db/issues/27331
      lock_status_req.add_transaction_ids(req.transaction_id());
      return DoGetLockStatus(&lock_status_req, resp, context, remote_tservers);
    }

    std::unordered_map<ObjectLockContext, LockInfoWithCounter> object_lock_info_map;
    RETURN_NOT_OK(GetObjectLockStatus(remote_tservers, resp, &object_lock_info_map));
    // Create a map to filter transactions from transaction coordinator for object locks
    // The bool value indicates whether this txn_id can be exposed to pg_locks.
    std::unordered_set<TransactionId> object_lock_txn_ids;
    for (const auto& [context, _] : object_lock_info_map) {
       object_lock_txn_ids.insert(context.txn_id);
    }

    const auto& min_txn_age_ms = req.min_txn_age_ms();
    const auto& max_num_txns = req.max_num_txns();
    RSTATUS_DCHECK(max_num_txns > 0, InvalidArgument,
                   "Request must contain max_num_txns > 0, got $0", max_num_txns);
    // Sleep before fetching old transactions and their involved tablets. This is necessary for
    // yb_lock_status tests that expect to see complete lock info of respective transaction(s).
    // Else, the coordinator might not return updated involved tablet(s) and we could end up
    // returning incomplete lock info for a given transaction.
    if (PREDICT_FALSE(FLAGS_TEST_delay_before_get_old_transactions_heartbeat_intervals > 0)) {
      auto delay_usec = FLAGS_TEST_delay_before_get_old_transactions_heartbeat_intervals
                        * FLAGS_transaction_heartbeat_usec;
      SleepFor(MonoDelta::FromMicroseconds(delay_usec));
    }

    std::vector<std::future<Result<OldTxnsRespInfo>>> res_futures;
    std::unordered_set<TabletId> status_tablet_ids;
    for (const auto& remote_tserver : remote_tservers) {
      auto txn_status_tablets = VERIFY_RESULT(
            client().GetTransactionStatusTablets(remote_tserver->cloud_info_pb()));

      RETURN_NOT_OK(remote_tserver->InitProxy(&client()));
      auto proxy = remote_tserver->proxy();
      for (const auto& tablet : txn_status_tablets.global_tablets) {
        res_futures.push_back(
            DoGetOldTransactionsForTablet(min_txn_age_ms, max_num_txns, remote_tserver, tablet));
        status_tablet_ids.insert(tablet);
      }
      for (const auto& tablet : txn_status_tablets.region_local_tablets) {
        res_futures.push_back(
            DoGetOldTransactionsForTablet(min_txn_age_ms, max_num_txns, remote_tserver, tablet));
        status_tablet_ids.insert(tablet);
      }
      // Query for oldest single shard waiting transactions as well.
      res_futures.push_back(
          DoGetOldSingleShardWaiters(min_txn_age_ms, max_num_txns, remote_tserver));
    }
    // Limit num transactions to max_num_txns for which lock status is being queried.
    //
    // TODO(pglocks): We could end up storing duplicate records for the same transaction in the
    // priority queue, and end up reporting locks of #transaction < max_num_txns. This will be
    // fixed once https://github.com/yugabyte/yugabyte-db/issues/18140 is addressed.
    std::priority_queue<OldTxnMetadataPtrVariant,
                        std::vector<OldTxnMetadataPtrVariant>,
                        OldTxnMetadataVariantComparator> old_txns_pq;
    StatusToPB(Status::OK(), resp->mutable_status());
    for (auto it = res_futures.begin();
         it != res_futures.end() && resp->status().code() == AppStatusPB::OK; ++it) {
      auto res = it->get();
      if (!res.ok()) {
        // A node could be unavailable. We need not fail the pg_locks query if we see at least one
        // response for all of the status tablets.
        LOG(INFO) << res.status();
        continue;
      }

      std::visit([&](auto&& old_txns_resp) {
        if (old_txns_resp->has_error()) {
          // The request is broadcast to all tservers, so ignore errors meaning only that this node
          // cannot serve the status tablet. The status_tablet_ids check below still fails the query
          // if no node answered for some status tablet.
          const auto error_code = old_txns_resp->error().code();
          if (error_code == TabletServerErrorPB::NOT_THE_LEADER ||
              error_code == TabletServerErrorPB::TABLET_NOT_FOUND ||
              error_code == TabletServerErrorPB::TABLET_NOT_RUNNING) {
            return;
          }
          const auto& s = StatusFromPB(old_txns_resp->error().status());
          StatusToPB(s, resp->mutable_status());
          return;
        }

        status_tablet_ids.erase(res->status_tablet_id);
        for (auto& old_txn : old_txns_resp->txn()) {
          auto old_txn_ptr =
              MakeSharedOldTxnMetadataVariant(std::move(old_txn), object_lock_txn_ids);
          if (!old_txn_ptr) {
            continue;
          }
          old_txns_pq.push(std::move(*old_txn_ptr));
          while (old_txns_pq.size() > max_num_txns) {
            VLOG(4) << "Dropping old transaction with metadata "
                    << std::visit([](auto&& arg) {
                         return arg->ShortDebugString();
                       }, old_txns_pq.top());
            old_txns_pq.pop();
          }
        }
      }, res->resp_ptr);
    }
    if (resp->status().code() != AppStatusPB::OK) {
      return Status::OK();
    }
    // Set status and return if we don't get a valid resp for all status tablets at least once.
    // It's ok if we get more than one resp for a status tablet, as we accumulate received
    // transactions and their involved tablets.
    if(!status_tablet_ids.empty()) {
      StatusToPB(
          STATUS_FORMAT(IllegalState,
                        "Couldn't fetch old transactions for the following status tablets: $0",
                        status_tablet_ids),
          resp->mutable_status());
      return Status::OK();
    }

    uint64_t max_single_shard_waiter_start_time = 0;
    bool include_single_shard_waiters = false;
    std::unordered_set<TransactionId> allowed_txn_ids;
    while (!old_txns_pq.empty()) {
      auto& old_txn = old_txns_pq.top();
      std::visit(OldTxnMetadataPtrVariantVisitor {
        [&](const OldSingleShardWaiterMetadataPBPtr& arg) {
          include_single_shard_waiters = true;
          if (max_single_shard_waiter_start_time == 0) {
            max_single_shard_waiter_start_time = arg->start_time();
          }
          (*lock_status_req.mutable_transactions_by_tablet())[arg->tablet()];
        },
        [&](const OldTransactionMetadataPBPtr& arg) {
          if (max_single_shard_waiter_start_time == 0) {
            max_single_shard_waiter_start_time = arg->start_time();
          }
          auto& txn_id = arg->transaction_id();
          auto& node_entry = (*resp->mutable_transactions_by_node())[arg->host_node_uuid()];
          node_entry.add_transaction_ids(txn_id);
          auto& involved_tablets = arg->tablets();
          for (const auto& tablet_id : involved_tablets) {
            // DDL statements might have master tablet as one of their involved tablets, skip it.
            if (tablet_id == master::kSysCatalogTabletId) {
              continue;
            }
            auto& tablet_entry = (*lock_status_req.mutable_transactions_by_tablet())[tablet_id];
            auto* transaction = tablet_entry.add_transactions();
            transaction->set_id(txn_id);
            transaction->mutable_aborted()->Swap(arg->mutable_aborted_subtxn_set());
          }
          auto decoded_txn_id_or_status = FullyDecodeTransactionId(txn_id);
          if (!decoded_txn_id_or_status.ok()) {
            LOG(WARNING) << "Failed to decode txn id: " << decoded_txn_id_or_status.status();
            return;
          }
          allowed_txn_ids.insert(*decoded_txn_id_or_status);
        }
      }, old_txn);
      old_txns_pq.pop();
    }

    // Populate the response with consolidated object locks info.
    for (auto& [context, object_lock_info] : object_lock_info_map) {
      if (allowed_txn_ids.contains(context.txn_id)) {
        resp->add_object_lock_infos()->Swap(&object_lock_info.first);
      }
    }
    VLOG(4) << "Added " << resp->object_lock_infos_size() << " object locks to response";

    if (include_single_shard_waiters) {
      lock_status_req.set_max_single_shard_waiter_start_time_us(max_single_shard_waiter_start_time);
    }
    TEST_PAUSE_IF_FLAG(TEST_pause_get_lock_status);
    auto remote_tservers_with_locks = VERIFY_RESULT(
        ReplaceSplitTabletsAndGetLocations(&lock_status_req));
    return DoGetLockStatus(&lock_status_req, resp, context, remote_tservers_with_locks);
  }

  // Merges the src PgGetLockStatusResponsePB into dest, while preserving existing entries in dest.
  Status MergeLockStatusResponse(PgGetLockStatusResponsePB* dest,
                                 PgGetLockStatusResponsePB* src) {
    if (src->status().code() != AppStatusPB::OK) {
      return StatusFromPB(src->status());
    }
    dest->add_node_locks()->Swap(src->mutable_node_locks(0));
    for (auto i = 0 ; i < src->node_locks_size() ; i++) {
      dest->add_node_locks()->Swap(src->mutable_node_locks(i));
    }
    return Status::OK();
  }

  // Get object lock status from all tablet servers and the master.
  //
  // The function first collects object lock status from all tablet servers.
  // Then, to accurately determine the state of global locks (those that span across
  // the master and all tablet servers), it collects lock status from the master.
  // A global lock is considered GRANTED only if all participants(the master and
  // every tablet server) report it as GRANTED. If any participant reports it as WAITING,
  // or if any participant is missing, the global lock is treated as WAITING.
  Status GetObjectLockStatus(
      const std::vector<RemoteTabletServerPtr>& remote_tservers,
      PgGetLockStatusResponsePB* resp,
      std::unordered_map<ObjectLockContext, LockInfoWithCounter>* object_lock_info_map) {
    if (!FLAGS_enable_object_locking_for_table_locks) {
      return Status::OK();
    }

    // Blocker (blocked_by) info is only present on the node(s) where the lock is waiting, and the
    // merge logic below Swaps whole ObjectLockInfoPBs (which would drop blockers). Accumulate the
    // union of blocking transactions per lock context here and stamp it onto the final entries.
    std::unordered_map<ObjectLockContext, std::set<std::string>> blockers_by_context;

    // Collect object lock infos from all tservers.
    GetObjectLockStatusRequestPB req;
    std::vector<std::future<Status>> status_futures;
    status_futures.reserve(remote_tservers.size());
    std::vector<std::shared_ptr<GetObjectLockStatusResponsePB>> node_responses;
    node_responses.reserve(remote_tservers.size());
    for (const auto& remote_tserver : remote_tservers) {
      RETURN_NOT_OK(remote_tserver->InitProxy(&client()));
      auto proxy = remote_tserver->proxy();
      auto status_promise = std::make_shared<std::promise<Status>>();
      status_futures.push_back(status_promise->get_future());
      auto node_resp = std::make_shared<GetObjectLockStatusResponsePB>();
      node_responses.push_back(node_resp);
      std::shared_ptr<rpc::RpcController> controller = std::make_shared<rpc::RpcController>();
      proxy->GetObjectLockStatusAsync(
          req, node_resp.get(), controller.get(), [controller, status_promise] {
            status_promise->set_value(controller->status());
          });
    }

    // Collect global object lock infos from master.
    // There may be some global locks , waiting on the master, are not yet be visible to TServers.
    // Also ensures accurate wait_start timestamps, since master observes the earliest wait times.
    auto master_proxy = std::make_shared<master::MasterDdlProxy>(
        &client().proxy_cache(), client().GetMasterLeaderAddress());
    master::GetObjectLockStatusRequestPB master_req;
    master::GetObjectLockStatusResponsePB master_resp;
    auto master_controller = std::make_shared<rpc::RpcController>();
    auto master_promise = std::make_shared<std::promise<Status>>();
    master_proxy->GetObjectLockStatusAsync(
        master_req, &master_resp, master_controller.get(),
        [master_controller, master_promise] {
          master_promise->set_value(master_controller->status());
        });

    // Process responses from tservers
    for (size_t i = 0; i < status_futures.size(); i++) {
      auto& node_resp = node_responses[i];
      auto s = status_futures[i].get();
      if (!s.ok()) {
        return s;
      }
      if (node_resp->has_error()) {
        *resp->mutable_status() = node_resp->error().status();
        return Status::OK();
      }
      VLOG(4) << "Processing GetObjectLockStatusResponsePB from tserver: "
              << node_resp->ShortDebugString();
      for (int j = 0; j < node_resp->object_lock_infos_size(); j++) {
        auto* lock_infos = node_resp->mutable_object_lock_infos(j);
        auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(lock_infos->transaction_id()));
        ObjectLockContext context{
            txn_id,
            lock_infos->subtransaction_id(),
            lock_infos->database_oid(),
            lock_infos->relation_oid(),
            lock_infos->object_oid(),
            lock_infos->object_sub_oid(),
            lock_infos->mode()
          };
        for (const auto& blocker : lock_infos->blocking_txn_ids()) {
          blockers_by_context[context].insert(blocker);
        }
        auto [it, inserted] = object_lock_info_map->try_emplace(
          context, LockInfoWithCounter{ObjectLockInfoPB(), 1});
        auto& existing_lock_info = it->second.first;
        if (inserted) {
          // First time seeing this lock
          existing_lock_info.Swap(lock_infos);
          continue;
        }
        // We've seen this lock before, increment counter
        it->second.second++;
        // If existing lock is GRANTED but current one is WAITING, replace with WAITING
        // (A globally acquired lock is only truly granted if all servers grant it)
        if (existing_lock_info.lock_state() == ObjectLockState::GRANTED &&
            lock_infos->lock_state() == ObjectLockState::WAITING) {
          VLOG(4) << "Replacing GRANTED lock with WAITING lock for txn_id: " << txn_id
                  << ", subtxn_id: " << lock_infos->subtransaction_id()
                  << ", object_oid: " << lock_infos->object_oid()
                  << ", database_oid: " << lock_infos->database_oid()
                  << ", lock_type: " << TableLockType_Name(lock_infos->mode());
          existing_lock_info.Swap(lock_infos);
        }
      }
    }

    // Process responses from master
    // A global lock is treated GRANTED only if it's granted on the master AND all tablet servers.
    auto s = master_promise->get_future().get();
    if (!s.ok()) {
      return s;
    }
    if (master_resp.has_error()) {
      *resp->mutable_status() = master_resp.error().status();
      return Status::OK();
    }
    VLOG(4) << "Processing GetObjectLockStatusResponsePB from master: "
            << master_resp.ShortDebugString();
    for (int i = 0; i < master_resp.object_lock_infos_size(); i++) {
      auto* lock_infos = master_resp.mutable_object_lock_infos(i);
      auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(lock_infos->transaction_id()));
      ObjectLockContext context{
          txn_id,
          lock_infos->subtransaction_id(),
          lock_infos->database_oid(),
          lock_infos->relation_oid(),
          lock_infos->object_oid(),
          lock_infos->object_sub_oid(),
          lock_infos->mode()
        };
      for (const auto& blocker : lock_infos->blocking_txn_ids()) {
        blockers_by_context[context].insert(blocker);
      }
      auto [it, inserted] = object_lock_info_map->try_emplace(
        context, LockInfoWithCounter{ObjectLockInfoPB(), 1});
      auto& existing_lock_info = it->second.first;
      auto tserver_count = it->second.second;
      if (!inserted && tserver_count == remote_tservers.size() &&
          existing_lock_info.lock_state() == ObjectLockState::GRANTED) {
        continue;
      }
      // If the lock was not reported by all tablet servers as GRANTED, treat the
      // global lock as WAITING.
      // Note: The wait_start timestamp will be from the master(first lock acquisition)
      lock_infos->set_lock_state(ObjectLockState::WAITING);
      existing_lock_info.Swap(lock_infos);
    }

    // Stamp the unioned blocker info onto the consolidated entries. Swaps above may have carried
    // over or dropped per-node blockers, so rebuild from the accumulated union to be consistent.
    for (auto& [context, lock_info_with_counter] : *object_lock_info_map) {
      auto& lock_info = lock_info_with_counter.first;
      lock_info.clear_blocking_txn_ids();
      auto blockers_it = blockers_by_context.find(context);
      if (blockers_it == blockers_by_context.end()) {
        continue;
      }
      for (const auto& blocker : blockers_it->second) {
        lock_info.add_blocking_txn_ids(blocker);
      }
    }

    return Status::OK();
  }

  Status DoGetLockStatus(
      GetLockStatusRequestPB* req, PgGetLockStatusResponsePB* resp,
      rpc::RpcContext* context, const std::vector<RemoteTabletServerPtr>& remote_tservers,
      int retry_attempt = 0) {
    if (PREDICT_FALSE(FLAGS_TEST_delay_before_get_locks_status_ms > 0)) {
      AtomicFlagSleepMs(&FLAGS_TEST_delay_before_get_locks_status_ms);
    }

    VLOG(4) << "Request to DoGetLockStatus: " << req->ShortDebugString()
            << ", with existing response state " << resp->ShortDebugString();
    if (req->transactions_by_tablet().empty() && req->transaction_ids().empty()) {
      StatusToPB(Status::OK(), resp->mutable_status());
      return Status::OK();
    }

    std::vector<std::future<Status>> status_futures;
    status_futures.reserve(remote_tservers.size());
    std::vector<std::shared_ptr<GetLockStatusResponsePB>> node_responses;
    node_responses.reserve(remote_tservers.size());
    for (const auto& remote_tserver : remote_tservers) {
      RETURN_NOT_OK(remote_tserver->InitProxy(&client()));
      auto proxy = remote_tserver->proxy();
      auto status_promise = std::make_shared<std::promise<Status>>();
      status_futures.push_back(status_promise->get_future());
      auto node_resp = std::make_shared<GetLockStatusResponsePB>();
      node_responses.push_back(node_resp);
      std::shared_ptr<rpc::RpcController> controller = std::make_shared<rpc::RpcController>();
      proxy->GetLockStatusAsync(
          *req, node_resp.get(), controller.get(), [controller, status_promise] {
            status_promise->set_value(controller->status());
          });
    }

    for (size_t i = 0; i < status_futures.size(); i++) {
      auto& node_resp = node_responses[i];
      auto s = status_futures[i].get();
      if (!s.ok()) {
        resp->Clear();
        return s;
      }
      if (node_resp->has_error()) {
        resp->Clear();
        *resp->mutable_status() = node_resp->error().status();
        return Status::OK();
      }
      auto* node_locks = resp->add_node_locks();
      node_locks->set_permanent_uuid(remote_tservers[i]->permanent_uuid());
      node_locks->mutable_tablet_lock_infos()->Swap(node_resp->mutable_tablet_lock_infos());
      VLOG(4) << "Adding node locks to PgGetLockStatusResponsePB: "
              << node_locks->ShortDebugString();
    }

    RETURN_NOT_OK_PREPEND(RefineAccumulatedLockStatusResp(req, resp),
                          "Error refining accumulated LockStatus responses.");
    if (!req->transactions_by_tablet().empty()) {
      // We haven't heard back from all involved tablets, retry GetLockStatusRequest on the
      // tablets missing in the response if we haven't maxed out on the retry attempts.
      if (retry_attempt > FLAGS_get_locks_status_max_retry_attempts) {
        return STATUS_FORMAT(
            IllegalState, "Expected to see involved tablet(s) $0 in PgGetLockStatusResponsePB",
            req->ShortDebugString());
      }
      LOG_WITH_FUNC(INFO) << "Retrying DoGetLockStatus for remaining tablets "
                          << "(attempt " << retry_attempt + 1 << "). Due to missing tablets: "
                          << req->ShortDebugString();
      AtomicFlagSleepMs(&FLAGS_pg_locks_retry_delay_ms);
      PgGetLockStatusResponsePB sub_resp;
      for (const auto& node_txn_pair : resp->transactions_by_node()) {
        sub_resp.mutable_transactions_by_node()->insert(node_txn_pair);
      }
      RETURN_NOT_OK(DoGetLockStatus(
          req, &sub_resp, context, VERIFY_RESULT(ReplaceSplitTabletsAndGetLocations(req)),
          ++retry_attempt));
      RETURN_NOT_OK(MergeLockStatusResponse(resp, &sub_resp));
    }
    StatusToPB(Status::OK(), resp->mutable_status());
    return Status::OK();
  }

  // Refines PgGetLockStatusResponsePB by dropping duplicate lock responses for a given tablet.
  Status RefineAccumulatedLockStatusResp(GetLockStatusRequestPB* req,
                                         PgGetLockStatusResponsePB* resp) {
    // Track the highest seen term for each tablet id.
    std::map<TabletId, uint64_t> peer_term;
    for (const auto& node_lock : resp->node_locks()) {
      for (const auto& tablet_lock_info : node_lock.tablet_lock_infos()) {
        const auto& tablet_id = tablet_lock_info.tablet_id();
        peer_term[tablet_id] = std::max(peer_term[tablet_id], tablet_lock_info.term());
      }
    }

    std::set<TransactionId> seen_transactions;
    for (auto& node_lock : *resp->mutable_node_locks()) {
      auto* tablet_lock_infos = node_lock.mutable_tablet_lock_infos();
      for (auto lock_it = tablet_lock_infos->begin(); lock_it != tablet_lock_infos->end();) {
        const auto& tablet_id = lock_it->tablet_id();
        auto max_term_for_tablet = peer_term[tablet_id];
        if (lock_it->term() < max_term_for_tablet) {
          LOG(INFO) << "Dropping lock info from stale peer of tablet " << lock_it->tablet_id()
                    << " from node " << node_lock.permanent_uuid()
                    << " with term " << lock_it->term()
                    << " less than highest term seen " << max_term_for_tablet
                    << ". This should be rare but is not an error otherwise.";
          lock_it = node_lock.mutable_tablet_lock_infos()->erase(lock_it);
          continue;
        }
        // TODO(pglocks): We don't fetch involved tablets when the incoming PgGetLockStatusRequestPB
        // has transaction_id field set. Once https://github.com/yugabyte/yugabyte-db/issues/16913
        // is addressed remove !req->transaction_ids().empty() in the below check.
        RSTATUS_DCHECK(
            !req->transaction_ids().empty() || req->transactions_by_tablet().count(tablet_id) == 1,
            IllegalState, "Found tablet $0 more than once in PgGetLockStatusResponsePB", tablet_id);
        req->mutable_transactions_by_tablet()->erase(tablet_id);

        for (auto& txn : lock_it->transaction_locks()) {
          seen_transactions.insert(VERIFY_RESULT(FullyDecodeTransactionId(txn.id())));
        }
        lock_it++;
      }
    }

    // Ensure that the response contains host node uuid for all involved transactions.
    for (const auto& [_, txn_list] : resp->transactions_by_node()) {
      for (const auto& txn : txn_list.transaction_ids()) {
        seen_transactions.erase(VERIFY_RESULT(FullyDecodeTransactionId(txn)));
      }
    }
    // TODO(pglocks): We currently don't populate transaction's host node info when the incoming
    // PgGetLockStatusRequestPB has transaction_id field set. This shouldn't be the case once
    // https://github.com/yugabyte/yugabyte-db/issues/16913 is addressed. As part of the fix,
    // remove !req.transaction_ids().empty() in the below check.
    RSTATUS_DCHECK(
        seen_transactions.empty() || !req->transaction_ids().empty(), IllegalState,
        Format("Host node uuid not set for transactions: $0", yb::ToString(seen_transactions)));
    return Status::OK();
  }

  Status TabletServerCount(
      const PgTabletServerCountRequestPB& req, PgTabletServerCountResponsePB* resp,
      rpc::RpcContext* context) {
    int result = 0;
    RETURN_NOT_OK(client().TabletServerCount(&result, req.primary_only(), /* use_cache= */ true));
    resp->set_count(result);
    return Status::OK();
  }

  Status ListLiveTabletServers(
      const PgListLiveTabletServersRequestPB& req, PgListLiveTabletServersResponsePB* resp,
      rpc::RpcContext* context) {
    auto tablet_servers_info = VERIFY_RESULT(client().ListLiveTabletServers(req.primary_only()));
    for (const auto& server : tablet_servers_info.tablet_servers) {
      server.ToPB(resp->mutable_servers()->Add());
    }
    resp->set_universe_uuid(VERIFY_RESULT(tablet_server_.GetUniverseUuid()));
    return Status::OK();
  }

  Status ListSlotEntries(
      const PgListSlotEntriesRequestPB& req, PgListSlotEntriesResponsePB* resp,
      rpc::RpcContext* context) {
    // cdc_state is only created with the first CDC/xCluster stream, so don't wait for it here.
    if (!VERIFY_RESULT(cdc_state_table_->TableExists())) {
      return Status::OK();
    }

    Status iteration_status;
    auto range_result = VERIFY_RESULT(cdc_state_table_->GetTableRange(
        cdc::CDCStateTableEntrySelector()
            .IncludeConfirmedFlushLSN()
            .IncludeRestartLSN()
            .IncludeXmin()
            .IncludeRecordIdCommitTime()
            .IncludeLastPubRefreshTime()
            .IncludeActivePid(),
        &iteration_status));

    for (const auto& entry_result : range_result) {
      RETURN_NOT_OK(entry_result);
      const auto& entry = *entry_result;
      if (entry.key.tablet_id != kCDCSDKSlotEntryTabletId) {
        continue;
      }
      RSTATUS_DCHECK(
          entry.confirmed_flush_lsn.has_value(), IllegalState,
          "Slot entry for stream $0 does not have confirmed flush LSN", entry.key.stream_id);
      RSTATUS_DCHECK(
          entry.restart_lsn.has_value(), IllegalState,
          "Slot entry for stream $0 does not have restart LSN", entry.key.stream_id);
      RSTATUS_DCHECK(
          entry.xmin.has_value(), IllegalState, "Slot entry for stream $0 does not have xmin",
          entry.key.stream_id);
      RSTATUS_DCHECK(
          entry.record_id_commit_time.has_value(), IllegalState,
          "Slot entry for stream $0 does not have record id commit time", entry.key.stream_id);
      RSTATUS_DCHECK(
          entry.last_pub_refresh_time.has_value(), IllegalState,
          "Slot entry for stream $0 does not have last pub refresh time", entry.key.stream_id);

      auto slot_entry = resp->add_slot_entries();
      slot_entry->set_stream_id(entry.key.stream_id.ToString());
      slot_entry->set_confirmed_flush_lsn(entry.confirmed_flush_lsn.value());
      slot_entry->set_restart_lsn(entry.restart_lsn.value());
      slot_entry->set_xmin(entry.xmin.value());
      slot_entry->set_record_id_commit_time_ht(entry.record_id_commit_time.value());
      slot_entry->set_last_pub_refresh_time(entry.last_pub_refresh_time.value());
      // Unset until the slot is streamed for the first time.
      slot_entry->set_active_pid(entry.active_pid.value_or(0));
    }

    return Status::OK();
  }

  Status ListReplicationSlots(
      const PgListReplicationSlotsRequestPB& req, PgListReplicationSlotsResponsePB* resp,
      rpc::RpcContext* context) {
    auto streams = VERIFY_RESULT(client().ListCDCSDKStreams());

    // Determine latest active time of each stream if there are any.
    std::unordered_map<xrepl::StreamId, uint64_t> stream_to_latest_active_time;
    // stream id -> ((confirmed_flush, restart_lsn), (xmin, record_id_commit_time))
    std::unordered_map<
        xrepl::StreamId, std::pair<std::pair<uint64_t, uint64_t>, std::pair<uint32_t, uint64_t>>>
        stream_to_metadata;
    // stream id -> last_pub_refresh_time
    std::unordered_map<xrepl::StreamId, uint64_t> stream_to_last_pub_refresh_time;
    std::unordered_map<xrepl::StreamId, uint64_t> stream_to_active_pid;

    if (!streams.empty()) {
      Status iteration_status;
      auto range_result = VERIFY_RESULT(cdc_state_table_->GetTableRange(
          cdc::CDCStateTableEntrySelector()
              .IncludeActiveTime()
              .IncludeConfirmedFlushLSN()
              .IncludeRestartLSN()
              .IncludeXmin()
              .IncludeRecordIdCommitTime()
              .IncludeLastPubRefreshTime()
              .IncludeActivePid(),
          &iteration_status));

      int cdc_state_table_result_count = 0;
      for (auto entry_result : range_result) {
        cdc_state_table_result_count++;
        RETURN_NOT_OK(entry_result);
        const auto& entry = *entry_result;

        VLOG_WITH_FUNC(4) << "Received entry from CDC state table for stream_id: "
                          << entry.key.stream_id << ", tablet_id: " << entry.key.tablet_id
                          << ", active_time: "
                          << (entry.active_time.has_value() ? *entry.active_time : 0);

        auto stream_id = entry.key.stream_id;
        auto active_time = entry.active_time;

        // The special entry storing the replication slot metadata set during the stream creation.
        if (entry.key.tablet_id == kCDCSDKSlotEntryTabletId) {
          DCHECK(!stream_to_metadata.contains(stream_id));
          DCHECK(entry.confirmed_flush_lsn.has_value());
          DCHECK(entry.restart_lsn.has_value());
          DCHECK(entry.xmin.has_value());
          DCHECK(entry.record_id_commit_time.has_value());
          DCHECK(entry.last_pub_refresh_time.has_value());

          stream_to_metadata[stream_id] = std::make_pair(
              std::make_pair(*entry.confirmed_flush_lsn, *entry.restart_lsn),
              std::make_pair(*entry.xmin, *entry.record_id_commit_time));
          stream_to_last_pub_refresh_time[stream_id] = *entry.last_pub_refresh_time;
          stream_to_active_pid[stream_id] = entry.active_pid.has_value() ? *entry.active_pid : 0;
          continue;
        }

        // If active_time isn't populated, then the (stream_id, tablet_id) pair hasn't been consumed
        // yet by the client. So treat it is as an inactive case. Also since the sys catalog
        // tablet's entries are added for internal usage only, do not use them for checking if the
        // stream is active.
        if (!active_time || entry.key.tablet_id == master::kSysCatalogTabletId) {
          continue;
        }

        if (stream_to_latest_active_time.contains(stream_id)) {
          stream_to_latest_active_time[stream_id] =
              std::max(stream_to_latest_active_time[stream_id], *active_time);
        } else {
          stream_to_latest_active_time[stream_id] = *active_time;
        }
      }
      SCHECK(
          iteration_status.ok(), InternalError, "Unable to read the CDC state table",
          iteration_status);

      VLOG_WITH_FUNC(4) << "Received a total of " << cdc_state_table_result_count
                        << " entries from the CDC state table";
    }

    auto current_time = GetCurrentTimeMicros();
    for (const auto& stream : streams) {
      auto stream_id = xrepl::StreamId::FromString(stream.stream_id);
      RSTATUS_DCHECK(
          stream_id.ok(),
          IllegalState, "Received invalid stream_id: $0 from ListCDCSDKStreams", stream.stream_id);

      auto replication_slot = resp->mutable_replication_slots()->Add();
      replication_slot->set_yb_lsn_type(stream.replication_slot_lsn_type);
      stream.ToPB(replication_slot);
      auto it = stream_to_latest_active_time.find(*stream_id);
      auto last_active_time_micros = (it != stream_to_latest_active_time.end()) ? it->second : 0;
      auto is_stream_active =
          current_time - last_active_time_micros <=
          1000 * FLAGS_ysql_cdc_active_replication_slot_window_ms;
      replication_slot->set_replication_slot_status(
          (is_stream_active) ? ReplicationSlotStatus::ACTIVE : ReplicationSlotStatus::INACTIVE);

      auto expiration_threshold_micros =
          static_cast<int64_t>(1000 * FLAGS_cdc_intent_retention_ms);
      int64_t idle_duration_micros;
      // If the active time has not been set yet implying no tables are present in the database
      // we use the consistent snapshot time to check if the slot/stream has expired or not
      if (!stream_to_latest_active_time.contains(*stream_id)) {
        idle_duration_micros =
            current_time -
            HybridTime(stream_to_metadata[*stream_id].second.second).GetPhysicalValueMicros();
      } else {
        idle_duration_micros = current_time - stream_to_latest_active_time[*stream_id];
      }

      auto is_stream_expired = idle_duration_micros > expiration_threshold_micros;
      replication_slot->set_expired(is_stream_expired);

      if (stream_to_metadata.contains(*stream_id)) {
        auto slot_metadata = stream_to_metadata[*stream_id];
        replication_slot->set_confirmed_flush_lsn(slot_metadata.first.first);
        replication_slot->set_restart_lsn(slot_metadata.first.second);
        replication_slot->set_xmin(slot_metadata.second.first);
        replication_slot->set_record_id_commit_time_ht(slot_metadata.second.second);
        replication_slot->set_last_pub_refresh_time(stream_to_last_pub_refresh_time[*stream_id]);
        replication_slot->set_active_pid(stream_to_active_pid[*stream_id]);
      } else {
        // TODO(#21780): This should never happen, so make this a DCHECK. We can do that after every
        // unit test that uses replication slots is updated to consistent snapshot stream.
        LOG(WARNING) << "The CDC state table metadata entry was not found for stream_id: "
                     << *stream_id << ", slot_name: " << replication_slot->slot_name();
      }
    }
    return Status::OK();
  }

  Status GetReplicationSlot(
      const PgGetReplicationSlotRequestPB& req, PgGetReplicationSlotResponsePB* resp,
      rpc::RpcContext* context) {
    std::unordered_map<uint32_t, PgReplicaIdentity> replica_identities;
    auto stream = VERIFY_RESULT(client().GetCDCStream(
        ReplicationSlotName(req.replication_slot_name()), &replica_identities));
    stream.ToPB(resp->mutable_replication_slot_info());

    auto m = resp->mutable_replication_slot_info()->mutable_replica_identity_map();
    for (const auto& replica_identity : replica_identities) {
      PgReplicaIdentityType replica_identity_value;
      switch (replica_identity.second) {
        case PgReplicaIdentity::DEFAULT:
          replica_identity_value = PgReplicaIdentityType::DEFAULT;
          break;
        case PgReplicaIdentity::FULL:
          replica_identity_value = PgReplicaIdentityType::FULL;
          break;
        case PgReplicaIdentity::NOTHING:
          replica_identity_value = PgReplicaIdentityType::NOTHING;
          break;
        case PgReplicaIdentity::CHANGE:
          replica_identity_value = PgReplicaIdentityType::CHANGE;
          break;
        default:
          RSTATUS_DCHECK(false, InternalError, "Invalid Replica Identity Type");
      }

      PgReplicaIdentityPB replica_identity_pb;
      replica_identity_pb.set_replica_identity(replica_identity_value);
      m->insert({replica_identity.first, std::move(replica_identity_pb)});
    }

    auto stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(stream.stream_id));
    bool is_slot_active;
    uint64_t confirmed_flush_lsn = 0;
    uint64_t restart_lsn = 0;
    uint32_t xmin = 0;
    uint64_t record_id_commit_time_ht;
    uint64_t last_pub_refresh_time = 0;
    uint64_t active_pid = 0;
    bool is_stream_expired;
    RETURN_NOT_OK(GetReplicationSlotInfoFromCDCState(
        stream_id, &is_slot_active, &confirmed_flush_lsn, &restart_lsn, &xmin,
        &record_id_commit_time_ht, &last_pub_refresh_time, &active_pid, &is_stream_expired));
    resp->mutable_replication_slot_info()->set_replication_slot_status(
        (is_slot_active) ? ReplicationSlotStatus::ACTIVE : ReplicationSlotStatus::INACTIVE);

    RSTATUS_DCHECK(
        confirmed_flush_lsn != 0 && restart_lsn != 0 && xmin != 0, InternalError,
        Format(
            "Unexpected value present in the CDC state table. confirmed_flush_lsn: $0, "
            "restart_lsn: $1, xmin: $2",
            confirmed_flush_lsn, restart_lsn, xmin));

    auto slot_info = resp->mutable_replication_slot_info();
    slot_info->set_confirmed_flush_lsn(confirmed_flush_lsn);
    slot_info->set_restart_lsn(restart_lsn);
    slot_info->set_xmin(xmin);
    slot_info->set_record_id_commit_time_ht(record_id_commit_time_ht);
    slot_info->set_last_pub_refresh_time(last_pub_refresh_time);
    slot_info->set_active_pid(active_pid);
    slot_info->set_expired(is_stream_expired);
    return Status::OK();
  }

  Status GetReplicationSlotInfoFromCDCState(
      const xrepl::StreamId& stream_id, bool* active, uint64_t* confirmed_flush_lsn,
      uint64_t* restart_lsn, uint32_t* xmin, uint64_t* record_id_commit_time_ht,
      uint64_t* last_pub_refresh_time, uint64_t* active_pid, bool* expired) {
    // TODO(#19850): Fetch only the entries belonging to the stream_id from the table.
    Status iteration_status;
    auto range_result = VERIFY_RESULT(cdc_state_table_->GetTableRange(
        cdc::CDCStateTableEntrySelector()
            .IncludeActiveTime()
            .IncludeConfirmedFlushLSN()
            .IncludeRestartLSN()
            .IncludeXmin()
            .IncludeRecordIdCommitTime()
            .IncludeLastPubRefreshTime()
            .IncludeActivePid(),
        &iteration_status));

    // Find the latest active time for the stream across all tablets.
    uint64_t last_activity_time_micros = 0;
    for (auto entry_result : range_result) {
      RETURN_NOT_OK(entry_result);
      const auto& entry = *entry_result;

      if (entry.key.stream_id != stream_id) {
        continue;
      }

      // The special entry storing the replication slot metadata set during the stream creation.
      if (entry.key.tablet_id == kCDCSDKSlotEntryTabletId) {
        DCHECK(entry.confirmed_flush_lsn.has_value());
        DCHECK(entry.restart_lsn.has_value());
        DCHECK(entry.xmin.has_value());
        DCHECK(entry.record_id_commit_time.has_value());
        DCHECK(entry.last_pub_refresh_time.has_value());

        *DCHECK_NOTNULL(confirmed_flush_lsn) = *entry.confirmed_flush_lsn;
        *DCHECK_NOTNULL(restart_lsn) = *entry.restart_lsn;
        *DCHECK_NOTNULL(xmin) = *entry.xmin;
        *DCHECK_NOTNULL(record_id_commit_time_ht) = *entry.record_id_commit_time;
        *DCHECK_NOTNULL(last_pub_refresh_time) = *entry.last_pub_refresh_time;
        *DCHECK_NOTNULL(active_pid) = entry.active_pid.has_value() ? *entry.active_pid : 0;
        continue;
      }

      auto active_time = entry.active_time;

      // If active_time isn't populated, then the (stream_id, tablet_id) pair hasn't been consumed
      // yet by the client. So treat it is as an inactive case. Also since the sys catalog
      // tablet's entries are added for internal usage only, do not use them for checking if the
      // stream is active.
      if (!active_time || entry.key.tablet_id == master::kSysCatalogTabletId) {
        continue;
      }

      last_activity_time_micros = std::max(last_activity_time_micros, *active_time);
    }
    SCHECK(
        iteration_status.ok(), InternalError, "Unable to read the CDC state table",
        iteration_status);

    *DCHECK_NOTNULL(active) =
        GetCurrentTimeMicros() - last_activity_time_micros <=
        1000 * FLAGS_ysql_cdc_active_replication_slot_window_ms;

    auto commit_idle_duration_micros =
        GetCurrentTimeMicros() - HybridTime(*record_id_commit_time_ht).GetPhysicalValueMicros();
    auto last_activity_idle_duration_micros = GetCurrentTimeMicros() - last_activity_time_micros;
    auto expiration_threshold_micros = 1000 * FLAGS_cdc_intent_retention_ms;
    *DCHECK_NOTNULL(expired) =
        (last_activity_time_micros == 0)
            ? (commit_idle_duration_micros > expiration_threshold_micros)
            : (last_activity_idle_duration_micros > expiration_threshold_micros);
    return Status::OK();
  }

  Status ExportTxnSnapshot(
      const PgExportTxnSnapshotRequestPB& req, PgExportTxnSnapshotResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG(1) << "ExportTxnSnapshot from " << RequestorString(context) << ": " << req.DebugString();
    auto session = VERIFY_RESULT(GetSession(req));
    const auto read_time = VERIFY_RESULT(session->GetTxnSnapshotReadTime(
        req.options(), context->GetClientDeadline()));
    resp->set_snapshot_id(VERIFY_RESULT(txn_snapshot_manager_.Register(
        session->id(), PgTxnSnapshot::Make(req.snapshot(), read_time))));
    return Status::OK();
  }

  Status CheckSessionTxnNotAborted(uint64_t session_id) {
    auto session_info = GetSessionInfo(session_id, TouchSession::kFalse);
    // An unknown session has no txn to check.
    return session_info.ok() ? (*session_info)->session().CheckSessionTxnNotAborted()
                             : Status::OK();
  }

  Result<PgTxnSnapshot> GetLocalPgTxnSnapshot(const PgTxnSnapshotLocalId& snapshot_id) {
    return txn_snapshot_manager_.Get(snapshot_id);
  }

  Status ImportTxnSnapshot(
      const PgImportTxnSnapshotRequestPB& req, PgImportTxnSnapshotResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG(1) << "ImportTxnSnapshot from " << RequestorString(context) << ": " << req.DebugString();
    auto snapshot = VERIFY_RESULT(txn_snapshot_manager_.Get(req.snapshot_id()));
    auto options = req.options();
    snapshot.read_time.ToPB(options.mutable_read_time_options()->mutable_read_time());
    RETURN_NOT_OK(VERIFY_RESULT(GetSession(req))->SetTxnSnapshotReadTime(
        options, context->GetClientDeadline()));
    snapshot.ToPBNoReadTime(*resp->mutable_snapshot());
    return Status::OK();
  }

  Status ClearExportedTxnSnapshots(
      const PgClearExportedTxnSnapshotsRequestPB& req, PgClearExportedTxnSnapshotsResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG(1) << "ClearExportedTxnSnapshots from " << RequestorString(context) << ": "
            << req.DebugString();
    txn_snapshot_manager_.UnregisterAll(req.session_id());
    return Status::OK();
  }

  Status GetIndexBackfillProgress(
      const PgGetIndexBackfillProgressRequestPB& req, PgGetIndexBackfillProgressResponsePB* resp,
      rpc::RpcContext* context) {
    std::vector<TableId> index_ids;
    for (const auto& index_id : req.index_ids()) {
      index_ids.emplace_back(PgObjectId::GetYbTableIdFromPB(index_id));
    }
    return client().GetIndexBackfillProgress(index_ids,
                                             resp->mutable_num_rows_read_from_table_for_backfill(),
                                             resp->mutable_num_rows_backfilled_in_index());
  }

  Status ValidatePlacement(
      const PgValidatePlacementRequestPB& req, PgValidatePlacementResponsePB* resp,
      rpc::RpcContext* context) {
    return client().ValidateReplicationInfo(req.replication_info());
  }

  Status GetTableDiskSize(
      const PgGetTableDiskSizeRequestPB& req, PgGetTableDiskSizeResponsePB* resp,
      rpc::RpcContext* context) {
    const auto table_id = req.has_yb_table_id() && !req.yb_table_id().empty()
        ? req.yb_table_id()
        : PgObjectId::GetYbTableIdFromPB(req.table_id());
    auto result = client().GetTableDiskSize(table_id);
    if (!result.ok()) {
      StatusToPB(result.status(), resp->mutable_status());
    } else {
      resp->set_size(result->table_size);
      resp->set_num_missing_tablets(result->num_missing_tablets);
    }
    return Status::OK();
  }

  Status CheckIfPitrActive(
      const PgCheckIfPitrActiveRequestPB& req, PgCheckIfPitrActiveResponsePB* resp,
      rpc::RpcContext* context) {
    auto res = client().CheckIfPitrActive();
    if (!res.ok()) {
      StatusToPB(res.status(), resp->mutable_status());
    } else {
      resp->set_is_pitr_active(*res);
    }
    return Status::OK();
  }

  bool ShouldIgnoreCall(
      const PgActiveSessionHistoryRequestPB& req, const rpc::RpcCallInProgressPB& call) {
    if (!call.has_wait_state()) {
      return true;
    }

    const auto& wait_state = call.wait_state();

    // Ignore log-appenders which are just Idle.
    if (wait_state.wait_state_code() == std::to_underlying(ash::WaitStateCode::kIdle)) {
      return true;
    }

    // Ignore ActiveSessionHistory/Perform/AcquireAdvisoryLock calls, if desired.
    if (req.ignore_ash_and_perform_calls() && wait_state.has_aux_info() &&
        wait_state.aux_info().has_method()) {
      const auto& method = wait_state.aux_info().method();
      if (method == "ActiveSessionHistory" || method == "AcquireAdvisoryLock") {
        return true;
      }
      // Ignore Perform calls unless waiting for xCluster safe time.
      if (method == "Perform" && wait_state.wait_state_code() !=
              std::to_underlying(ash::WaitStateCode::kXCluster_WaitForSafeTime)) {
        return true;
      }
    }

    return false;
  }

  void MaybeIncludeSample(
      tserver::WaitStatesPB* resp, const WaitStateInfoPB& wait_state_pb, int sample_size,
      int& samples_considered) {
    if (++samples_considered <= sample_size) {
      resp->add_wait_states()->CopyFrom(wait_state_pb);
    } else {
      int random_index = RandomUniformInt<int>(1, samples_considered);
      if (random_index <= sample_size) {
        resp->mutable_wait_states(random_index - 1)->CopyFrom(wait_state_pb);
      }
    }
  }

  void PopulateWaitStates(
      const PgActiveSessionHistoryRequestPB& req, const yb::rpc::RpcConnectionPB& conn,
      tserver::WaitStatesPB* resp, int sample_size, int& samples_considered) {
    for (const auto& call : conn.calls_in_flight()) {
      if (ShouldIgnoreCall(req, call)) {
        VLOG(3) << "Ignoring " << call.wait_state().ShortDebugString();
        continue;
      }
      MaybeIncludeSample(resp, call.wait_state(), sample_size, samples_considered);
    }
  }

  void GetRpcsWaitStates(
      const PgActiveSessionHistoryRequestPB& req, ash::Component component,
      tserver::WaitStatesPB* resp, int sample_size, int& samples_considered) {
    auto* messenger = tablet_server_.GetMessenger(component);
    if (!messenger) {
      return;
    }

    resp->set_component(std::to_underlying(component));

    rpc::DumpRunningRpcsRequestPB dump_req;
    rpc::DumpRunningRpcsResponsePB dump_resp;
    dump_req.set_include_traces(false);
    dump_req.set_get_wait_state(true);
    dump_req.set_dump_timed_out(false);
    dump_req.set_get_local_calls(true);
    dump_req.set_export_wait_state_code_as_string(req.export_wait_state_code_as_string());

    WARN_NOT_OK(messenger->DumpRunningRpcs(dump_req, &dump_resp), "DumpRunningRpcs failed");

    for (const auto& conn : dump_resp.inbound_connections()) {
      PopulateWaitStates(req, conn, resp, sample_size, samples_considered);
    }

    if (dump_resp.has_local_calls()) {
      PopulateWaitStates(req, dump_resp.local_calls(), resp, sample_size, samples_considered);
    }

    VLOG(3) << __PRETTY_FUNCTION__ << " wait-states: " << yb::ToString(resp->wait_states());
  }

  void AddWaitStatesToResponse(
      const ash::WaitStateTracker& tracker, bool export_wait_state_names,
      tserver::WaitStatesPB* resp, int sample_size, int& samples_considered) {
    Result<Uuid> local_uuid = Uuid::FromHexStringBigEndian(instance_id_);
    DCHECK_OK(local_uuid);
    resp->set_component(std::to_underlying(ash::Component::kTServer));
    for (auto& wait_state_ptr : tracker.GetWaitStates()) {
      if (!wait_state_ptr) {
        continue;
      }
      WaitStateInfoPB wait_state_pb;
      wait_state_ptr->ToPB(&wait_state_pb, export_wait_state_names);
      if (wait_state_pb.wait_state_code() == std::to_underlying(ash::WaitStateCode::kIdle)) {
        continue;
      }
      if (local_uuid) {
        local_uuid->ToBytes(wait_state_pb.mutable_metadata()->mutable_top_level_node_id());
      }
      MaybeIncludeSample(resp, wait_state_pb, sample_size, samples_considered);
    }
    VLOG_IF(2, resp->wait_states_size() > 0) << "Tracker call sending " << resp->ShortDebugString();
  }

  Status ActiveSessionHistory(
      const PgActiveSessionHistoryRequestPB& req, PgActiveSessionHistoryResponsePB* resp,
      rpc::RpcContext* context) {
    int tserver_samples_considered = 0;
    int cql_samples_considered = 0;
    int sample_size = req.sample_size();
    if (req.fetch_tserver_states()) {
      GetRpcsWaitStates(req, ash::Component::kTServer, resp->mutable_tserver_wait_states(),
          sample_size, tserver_samples_considered);
      AddWaitStatesToResponse(
          ash::SharedMemoryPgPerformTracker(), req.export_wait_state_code_as_string(),
          resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
      AddWaitStatesToResponse(
          ash::SharedMemoryPgAcquireObjectLockTracker(), req.export_wait_state_code_as_string(),
          resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
    }
    if (req.fetch_flush_and_compaction_states()) {
      AddWaitStatesToResponse(
          ash::FlushAndCompactionWaitStatesTracker(), req.export_wait_state_code_as_string(),
          resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
    }
    if (req.fetch_raft_log_appender_states()) {
      AddWaitStatesToResponse(
          ash::RaftLogWaitStatesTracker(), req.export_wait_state_code_as_string(),
          resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
    }
    if (req.fetch_cql_states()) {
      GetRpcsWaitStates(req, ash::Component::kYCQL, resp->mutable_cql_wait_states(),
          sample_size, cql_samples_considered);
    }
    AddWaitStatesToResponse(
        ash::XClusterPollerTracker(), req.export_wait_state_code_as_string(),
        resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
    AddWaitStatesToResponse(
        ash::MinRunningHybridTimeTracker(), req.export_wait_state_code_as_string(),
        resp->mutable_tserver_wait_states(), sample_size, tserver_samples_considered);
    float tserver_sample_weight =
        std::max(tserver_samples_considered, sample_size) * 1.0 / sample_size;
    float cql_sample_weight = std::max(cql_samples_considered, sample_size) * 1.0 / sample_size;
    resp->mutable_tserver_wait_states()->set_sample_weight(tserver_sample_weight);
    resp->mutable_cql_wait_states()->set_sample_weight(cql_sample_weight);
    return Status::OK();
  }

  Status GetTserverCatalogVersionInfo(
      const PgGetTserverCatalogVersionInfoRequestPB& req,
      PgGetTserverCatalogVersionInfoResponsePB* resp,
      rpc::RpcContext* context) {
    GetTserverCatalogVersionInfoRequestPB request;
    GetTserverCatalogVersionInfoResponsePB info;
    const auto db_oid = req.db_oid();
    request.set_size_only(req.size_only());
    request.set_db_oid(db_oid);
    RETURN_NOT_OK(tablet_server_.get_ysql_db_oid_to_cat_version_info_map(
        request, &info));
    if (req.size_only()) {
      // We only ask for the size of catalog version map in tserver and should not need to
      // populate any entries.
      DCHECK_EQ(info.entries_size(), 0);
      resp->set_num_entries(info.num_entries());
      return Status::OK();
    }
    // If db_oid is kPgInvalidOid, we ask for the catalog version map of all databases.
    // Otherwise, we only ask for the catalog version info for the given database.
    if (db_oid != kPgInvalidOid) {
      // In a race condition it is possible that the database db_oid is already
      // dropped from another node even through we are still connecting to
      // db_oid. When that happens info.entries_size() can be 0.
      DCHECK_LE(info.entries_size(), 1);
    }
    resp->mutable_entries()->Swap(info.mutable_entries());
    return Status::OK();
  }

  Status GetTserverCatalogMessageLists(
      const PgGetTserverCatalogMessageListsRequestPB& req,
      PgGetTserverCatalogMessageListsResponsePB* resp,
      rpc::RpcContext* context) {
    GetTserverCatalogMessageListsRequestPB request;
    GetTserverCatalogMessageListsResponsePB response;
    const auto db_oid = req.db_oid();
    const auto ysql_catalog_version = req.ysql_catalog_version();
    const auto num_catalog_versions = req.num_catalog_versions();
    request.set_db_oid(db_oid);
    request.set_ysql_catalog_version(ysql_catalog_version);
    request.set_num_catalog_versions(num_catalog_versions);
    RETURN_NOT_OK(tablet_server_.GetTserverCatalogMessageLists(request, &response));
    resp->mutable_entries()->Swap(response.mutable_entries());
    return Status::OK();
  }

  Status SetTserverCatalogMessageList(
      const PgSetTserverCatalogMessageListRequestPB& req,
      PgSetTserverCatalogMessageListResponsePB* resp,
      rpc::RpcContext* context) {
    const auto db_oid = req.db_oid();
    const auto is_breaking_change = req.is_breaking_change();
    const auto new_catalog_version = req.new_catalog_version();
    std::optional<std::string> message_list;
    if (req.message_list().has_message_list()) {
      message_list = req.message_list().message_list();
    }
    return const_cast<TabletServerIf&>(tablet_server_).SetTserverCatalogMessageList(
        db_oid, is_breaking_change, new_catalog_version, message_list);
  }

  void TriggerRelcacheInitConnection(
      const PgTriggerRelcacheInitConnectionRequestPB& req,
      PgTriggerRelcacheInitConnectionResponsePB* resp,
      rpc::RpcContext context) {
    TriggerRelcacheInitConnectionRequestPB request;
    request.set_database_name(req.database_name());
    auto shared_context = std::make_shared<rpc::RpcContext>(std::move(context));
    const_cast<TabletServerIf&>(tablet_server_).TriggerRelcacheInitConnection(
        request,
        [resp, shared_context](const Status& status) {
          Respond(status, resp, shared_context.get());
        });
  }

  Status IsObjectPartOfXRepl(
      const PgIsObjectPartOfXReplRequestPB& req, PgIsObjectPartOfXReplResponsePB* resp,
      rpc::RpcContext* context) {
    auto res = client().IsObjectPartOfXRepl(PgObjectId::GetYbTableIdFromPB(req.table_id()));
    if (!res.ok()) {
      StatusToPB(res.status(), resp->mutable_status());
    } else {
      resp->set_is_object_part_of_xrepl(*res);
    }
    return Status::OK();
  }

  Status IsNamespacePartOfCDCSDK(
      const PgIsNamespacePartOfCDCSDKRequestPB& req, PgIsNamespacePartOfCDCSDKResponsePB* resp,
      rpc::RpcContext* context) {
    auto namespace_id = GetPgsqlNamespaceId(req.database_oid());
    auto res = client().IsNamespacePartOfCDCSDK(namespace_id);
    if (!res.ok()) {
      StatusToPB(res.status(), resp->mutable_status());
    } else {
      resp->set_is_namespace_part_of_cdcsdk(*res);
    }
    return Status::OK();
  }

  // Runs the method of a session that belongs to a worker. The functor is called in a thread that
  // may block and holds the turn of the session. It gets the holder of the context and should
  // respond.
  template <class Holder, class F>
  PgSessionCoroutine RunInSessionTurn(
      LockablePgClientSessionPtr session, std::shared_ptr<Holder> holder,
      ash::WaitStateInfoPtr wait_state, dist_trace::TraceParent trace_parent,
      bool wait_for_writes, F functor) {
    auto& queue = *session->queue();
    const auto request = queue.TrackRequest();
    auto turn = co_await queue.Turn();
    auto status = ResultToStatus(turn);
    if (status.ok()) {
      if (wait_for_writes) {
        co_await queue.WritesFinished();
      }
      if constexpr (requires { holder->req().options().txn_serial_no(); }) {
        const auto pending =
            session->session().PendingReadTime(holder->req().options().txn_serial_no());
        if (pending) {
          co_await pending->WaitUntil(
              holder->context().GetClientDeadline(), [] { return false; });
        }
      }
      status = co_await queue.RunBlocking([&holder, &wait_state, &trace_parent, &functor] {
        ADOPT_WAIT_STATE(wait_state);
        SCOPED_WAIT_STATUS(OnCpu_Active);
        ADOPT_TRACE(holder->context().trace());
        dist_trace::ScopedAdoptSpan trace_scope(trace_parent);
        functor(*holder);
      });
    }
    if (!status.ok()) {
      Respond(status, &holder->resp(), &holder->context());
    }
  }

  template <class Req, class Resp, class F>
  void PostToSession(
      const Req& req, Resp* resp, rpc::RpcContext&& context, bool wait_for_writes, F&& functor) {
    auto session = DoGetSession(req.session_id());
    if (!session.ok()) {
      Respond(session.status(), resp, &context);
      return;
    }
    auto holder = MakeSharedFromMoveOnly(
        rpc::MakeTypedPBRpcContextHolder(req, resp, std::move(context)));
    auto& worker = (**session).queue()->worker();
    // The worker can start the request before the thread of the RPC leaves its wait status.
    ASH_ENABLE_CONCURRENT_UPDATES();
    worker.Post([this, session = std::move(*session), holder,
                 wait_state = ash::WaitStateInfo::CurrentWaitState(),
                 trace_parent = dist_trace::TraceParent(), wait_for_writes,
                 functor = std::forward<F>(functor)] {
      RunInSessionTurn(session, holder, wait_state, trace_parent, wait_for_writes, functor);
    });
  }

  [[nodiscard]] bool use_session_workers() const { return session_workers_ != nullptr; }

  void Perform(PgPerformRequestMsg* req, PgPerformResponseMsg* resp, rpc::RpcContext* context) {
    if (session_workers_) {
      auto session = DoGetSession(req->session_id());
      if (!session.ok()) {
        Respond(session.status(), resp, context);
        return;
      }
      (**session).session().RunPerform(*req, *resp, std::move(*context));
      return;
    }
    boost::container::small_vector<TableId, 4> table_ids;
    PreparePgTablesQuery(*req, table_ids);
    auto query = std::make_shared<PerformQuery>(
      *this, MakeTypedPBRpcContextHolder(*req, resp, std::move(*context)));
    table_cache_.GetTables(table_ids, query);
  }

  void InvalidateTableCache(const std::optional<PgTableCacheInvalidationFilter>& filter) {
    if (filter) {
      table_cache_.InvalidateDbTables(*filter);
      db_cache_.Invalidate(filter->dropped_dbs);
      return;
    }
    table_cache_.InvalidateAll(CoarseMonoClock::Now());
    db_cache_.Clear();
  }

  void BumpDatabaseSequenceCacheEpoch(PgOid db_oid) {
    sequence_cache_.BumpDatabaseEpoch(db_oid);
  }

  // Return the TabletServer hosting the specified status tablet.
  std::future<Result<RemoteTabletServerPtr>> GetTServerHostingStatusTablet(
      const TabletId& status_tablet_id, CoarseTimePoint deadline) {
    return MakeFuture<Result<RemoteTabletServerPtr>>([&](auto callback) {
      client().LookupTabletById(
          status_tablet_id, /* table =*/ nullptr, master::IncludeHidden::kFalse,
          master::IncludeDeleted::kFalse, deadline,
          [&, status_tablet_id, callback] (const auto& lookup_result) {
            if (!lookup_result.ok()) {
              return callback(lookup_result.status());
            }

            auto& remote_tablet = *lookup_result;
            if (!remote_tablet) {
              return callback(STATUS_FORMAT(
                  InvalidArgument,
                  Format("Status tablet with id: $0 not found", status_tablet_id)));
            }

            if (!remote_tablet->LeaderTServer()) {
              return callback(STATUS_FORMAT(
                  TryAgain, Format("Leader not found for tablet $0", status_tablet_id)));
            }
            const auto& permanent_uuid = remote_tablet->LeaderTServer()->permanent_uuid();
            auto remote_ts_or_status = tablet_server_.GetRemoteTabletServers({permanent_uuid});
            if (!remote_ts_or_status.ok()) {
              return callback(remote_ts_or_status.status());
            }
            callback((*remote_ts_or_status)[0]);
          },
          // Force a client cache refresh so as to not hit NOT_LEADER error.
          client::UseCache::kFalse);
    });
  }

  Status GetActiveTransactionList(
      const PgGetActiveTransactionListRequestPB& req, PgGetActiveTransactionListResponsePB* resp,
      rpc::RpcContext* context) {
    if (req.has_session_id()) {
      // Reporting on a session must not postpone its expiration, or a monitor polling this RPC
      // would keep an otherwise idle session alive.
      AddTransactionInfo(
          resp,
          VERIFY_RESULT(GetSessionInfo(req.session_id().value(), TouchSession::kFalse)).get());
      return Status::OK();
    }

    for (const auto& session : session_registry_.Snapshot()) {
      AddTransactionInfo(resp, session.get());
    }

    return Status::OK();
  }

  Status CancelTransaction(const PgCancelTransactionRequestPB& req,
                           PgCancelTransactionResponsePB* resp,
                           rpc::RpcContext* context) {
    if (req.transaction_id().empty()) {
      return STATUS_FORMAT(IllegalState,
                           "Transaction Id not provided in PgCancelTransactionRequestPB");
    }
    tserver::CancelTransactionRequestPB node_req;
    node_req.set_transaction_id(req.transaction_id());

    std::vector<RemoteTabletServerPtr> remote_tservers;
    if (req.status_tablet_id().empty()) {
      remote_tservers = VERIFY_RESULT(tablet_server_.GetRemoteTabletServers());
    } else {
      const auto& remote_ts = VERIFY_RESULT(GetTServerHostingStatusTablet(
          req.status_tablet_id(), context->GetClientDeadline()).get());
      remote_tservers.push_back(remote_ts);
      node_req.set_status_tablet_id(req.status_tablet_id());
    }

    std::vector<std::future<Status>> status_future;
    std::vector<tserver::CancelTransactionResponsePB> node_resp(remote_tservers.size());
    for (size_t i = 0 ; i < remote_tservers.size() ; i++) {
      RETURN_NOT_OK(remote_tservers[i]->InitProxy(&client()));
      const auto& proxy = remote_tservers[i]->proxy();
      auto controller = std::make_shared<rpc::RpcController>();
      status_future.push_back(
          MakeFuture<Status>([&, controller](auto callback) {
            proxy->CancelTransactionAsync(
                node_req, &node_resp[i], controller.get(), [callback, controller] {
              callback(controller->status());
            });
          }));
    }

    auto status = STATUS_FORMAT(NotFound, "Transaction not found.");
    resp->Clear();
    for (size_t i = 0 ; i < status_future.size() ; i++) {
      const auto& s = status_future[i].get();
      if (!s.ok()) {
        LOG(WARNING) << "CancelTransaction request to TS failed with status: " << s;
        continue;
      }

      if (node_resp[i].has_error()) {
        // Errors take precedence over TransactionStatus::ABORTED statuses. This needs to be done to
        // correctly handle cancelation requests of promoted txns. Ignore all NotFound statuses as
        // we collate them, collect all other error types.
        const auto& status_from_pb = StatusFromPB(node_resp[i].error().status());
        if (status_from_pb.IsNotFound()) {
          continue;
        }
        status = status_from_pb.CloneAndAppend("\n").CloneAndAppend(status.message());
      }

      // One of the TServers reported successfull cancelation of the transaction. Reset the status
      // if we haven't seen any errors other than NOT_FOUND from the remaining TServers.
      if (status.IsNotFound()) {
        status = Status::OK();
      }
    }

    StatusToPB(status, resp->mutable_status());
    return Status::OK();
  }

  Status YCQLStatementStats(const PgYCQLStatementStatsRequestPB& req,
      PgYCQLStatementStatsResponsePB* resp,
      rpc::RpcContext* context) {
    RETURN_NOT_OK(tablet_server_.YCQLStatementStats(req, resp));
    return Status::OK();
  }

  Status TabletsMetadata(
      const PgTabletsMetadataRequestPB& req, PgTabletsMetadataResponsePB* resp,
      rpc::RpcContext* context) {
    if (req.local_only()) {
      const auto& result = VERIFY_RESULT(tablet_server_.GetLocalTabletsMetadata());
      *resp->mutable_tablets() = {result.begin(), result.end()};
    } else {
      auto tablet_metadatas = VERIFY_RESULT(client().GetTabletsMetadata());
      *resp->mutable_tablets() = {tablet_metadatas.begin(), tablet_metadatas.end()};
    }
    return Status::OK();
  }

  Status GetTabletForKey(
      const PgGetTabletForKeyRequestPB& req, PgGetTabletForKeyResponsePB* resp,
      rpc::RpcContext* context) {
    auto tablet_metadata = VERIFY_RESULT(
        client().GetTabletsMetadata(req.table_id(), req.partition_key()));
    resp->set_tablet_id(tablet_metadata[0].tablet_id());
    return Status::OK();
  }

  Status ServersMetrics(
      const PgServersMetricsRequestPB& req, PgServersMetricsResponsePB* resp,
      rpc::RpcContext* context) {

    std::vector<tserver::PgServerMetricsInfoPB> result;
    std::vector<std::future<Status>> status_futures;
    std::vector<std::shared_ptr<GetMetricsResponsePB>> node_responses;

    GetMetricsRequestPB metrics_req;
    const auto remote_tservers = VERIFY_RESULT(tablet_server_.GetRemoteTabletServers());
    status_futures.reserve(remote_tservers.size());
    node_responses.reserve(remote_tservers.size());

    for (const auto& remote_tserver : remote_tservers) {
      RETURN_NOT_OK(remote_tserver->InitProxy(&client()));
      auto proxy = remote_tserver->proxy();
      auto status_promise = std::make_shared<std::promise<Status>>();
      status_futures.push_back(status_promise->get_future());
      auto node_resp = std::make_shared<GetMetricsResponsePB>();
      node_responses.push_back(node_resp);

      std::shared_ptr<rpc::RpcController> controller = std::make_shared<rpc::RpcController>();
      controller->set_timeout(MonoDelta::FromMilliseconds(5000));

      proxy->GetMetricsAsync(metrics_req, node_resp.get(), controller.get(),
      [controller, status_promise] {
        status_promise->set_value(controller->status());
      });
    }
    for (size_t i = 0; i < status_futures.size(); ++i) {
      auto& node_resp = node_responses[i];
      auto s = status_futures[i].get();
      tserver::PgServerMetricsInfoPB server_metrics;
      server_metrics.set_uuid(remote_tservers[i]->permanent_uuid());
      if (!s.ok()) {
        server_metrics.set_status(tserver::PgMetricsInfoStatus::ERROR);
        server_metrics.set_error(s.ToUserMessage());
      } else if (node_resp->has_error()) {
        server_metrics.set_status(tserver::PgMetricsInfoStatus::ERROR);
        server_metrics.set_error(node_resp->error().status().message());
      } else {
        server_metrics.mutable_metrics()->Swap(node_resp->mutable_metrics());
        server_metrics.set_status(tserver::PgMetricsInfoStatus::OK);
        server_metrics.set_error("");
      }
      result.emplace_back(std::move(server_metrics));
    }

    *resp->mutable_servers_metrics() = {result.begin(), result.end()};
    return Status::OK();
  }

  Status CronSetLastMinute(
      const PgCronSetLastMinuteRequestPB& req, PgCronSetLastMinuteResponsePB* resp,
      rpc::RpcContext* context) {
    auto controller = std::make_shared<rpc::RpcController>();
    controller->set_deadline(context->GetClientDeadline());

    stateful_service::PgCronSetLastMinuteRequestPB stateful_service_req;
    stateful_service_req.set_last_minute(req.last_minute());
    RETURN_NOT_OK(client::PgCronLeaderServiceClient(client()).PgCronSetLastMinute(
        stateful_service_req, context->GetClientDeadline()));

    return Status::OK();
  }

  Status CronGetLastMinute(
      const PgCronGetLastMinuteRequestPB& req, PgCronGetLastMinuteResponsePB* resp,
      rpc::RpcContext* context) {
    stateful_service::PgCronGetLastMinuteRequestPB stateful_service_req;
    auto stateful_service_resp =
        VERIFY_RESULT(client::PgCronLeaderServiceClient(client()).PgCronGetLastMinute(
            stateful_service_req, context->GetClientDeadline()));

    resp->set_last_minute(stateful_service_resp.last_minute());
    return Status::OK();
  }

  Status ListClones(
      const PgListClonesRequestPB& req, PgListClonesResponsePB* resp, rpc::RpcContext* context) {
    master::ListClonesResponsePB master_resp;
    RETURN_NOT_OK(client().ListClones(&master_resp));
    if (master_resp.has_error()) {
      return StatusFromPB(master_resp.error().status());
    }
    for (const auto& clone_state : master_resp.entries()) {
      if (clone_state.database_type() == YQL_DATABASE_PGSQL) {
        auto pg_clone_entry = resp->add_database_clones();
        if (clone_state.has_target_namespace_id()) {
          pg_clone_entry->set_db_id(
              VERIFY_RESULT(GetPgsqlDatabaseOid(clone_state.target_namespace_id())));
        }
        pg_clone_entry->set_db_name(clone_state.target_namespace_name());
        pg_clone_entry->set_parent_db_id(
            VERIFY_RESULT(GetPgsqlDatabaseOid(clone_state.source_namespace_id())));
        pg_clone_entry->set_parent_db_name(clone_state.source_namespace_name());
        pg_clone_entry->set_state(
            master::SysCloneStatePB_State_Name(clone_state.aggregate_state()));
        pg_clone_entry->set_as_of_time(clone_state.restore_time());
        if (clone_state.has_abort_message()) {
          pg_clone_entry->set_failure_reason(clone_state.abort_message());
        }
      }
    }
    return Status::OK();
  }

  Status GetYbSystemTableInfo(
      const PgGetYbSystemTableInfoRequestPB& req, PgGetYbSystemTableInfoResponsePB* resp,
      rpc::RpcContext* context) {
    PgOid oid = kPgInvalidOid;
    PgOid relfilenode = kPgInvalidOid;
    RETURN_NOT_OK(client().GetYsqlYbSystemTableInfo(
        req.namespace_oid(), req.table_name(), &oid, &relfilenode));
    resp->set_table_oid(oid);
    resp->set_relfilenode(relfilenode);
    return Status::OK();
  }

  Status QueryAutoAnalyze(
      const PgQueryAutoAnalyzeRequestPB& req, PgQueryAutoAnalyzeResponsePB* resp,
      rpc::RpcContext* context) {
    auto table = std::make_unique<client::TableHandle>();
    const client::YBTableName pg_auto_analyze_table =
        stateful_service::GetStatefulServiceTableName(StatefulServiceKind::PG_AUTO_ANALYZE);
    RETURN_NOT_OK(table->Open(pg_auto_analyze_table, &client()));
    auto session = client().NewSession(client().default_rpc_timeout());
    const client::YBqlReadOpPtr read_op = table->NewReadOp(session->arena());
    auto* const read_req = read_op->mutable_request();

    table->AddColumns(
        {yb::master::kPgAutoAnalyzeTableId, yb::master::kPgAutoAnalyzeMutations,
         yb::master::kPgAutoAnalyzeLastAnalyzeInfo, yb::master::kPgAutoAnalyzeCurrentAnalyzeInfo},
        read_req);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    RETURN_NOT_OK_PREPEND(
        session->TEST_ApplyAndFlush(read_op), "Failed to read from auto analyze table");

    auto database_oid = req.database_oid();
    auto rowblock = ql::RowsResult(read_op.get()).GetRowBlock();
    auto& row_schema = rowblock->schema();
    auto table_id_idx = row_schema.find_column(master::kPgAutoAnalyzeTableId);
    auto mutations_idx = row_schema.find_column(master::kPgAutoAnalyzeMutations);
    auto analyze_history_idx = row_schema.find_column(master::kPgAutoAnalyzeLastAnalyzeInfo);
    for (const auto& row : rowblock->rows()) {
        TableId table_id = row.column(table_id_idx).string_value();
        auto db_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTableId(table_id));
        if (db_oid != database_oid)
            continue;
        auto pg_auto_analyze_entry = resp->add_rows();
        auto table_oid = VERIFY_RESULT(GetPgsqlTableOid(table_id));
        int64_t mutations = row.column(mutations_idx).int64_value();
        pg_auto_analyze_entry->set_table_oid(table_oid);
        pg_auto_analyze_entry->set_mutations(mutations);
        auto last_analyze_qlvalue = row.column(analyze_history_idx);
        if (!last_analyze_qlvalue.IsNull()
            && last_analyze_qlvalue.value_case() == QLValuePB::kJsonbValue) {
            pg_auto_analyze_entry->set_last_analyze_info(last_analyze_qlvalue.jsonb_value());
        }
    }
    return Status::OK();
  }

  Status ResetAutoAnalyzeMutationCounters(
      const PgResetAutoAnalyzeMutationCountersRequestPB& req,
      PgResetAutoAnalyzeMutationCountersResponsePB* resp, rpc::RpcContext* context) {
    if (!FLAGS_ysql_enable_auto_analyze_infra || !FLAGS_ysql_enable_auto_analyze) {
      return Status::OK();
    }

    const auto table_id =
        PgObjectId(req.database_oid(), req.table_relfilenode_oid()).GetYbTableId();

    client::TableHandle table;
    RETURN_NOT_OK(table.Open(
        stateful_service::GetStatefulServiceTableName(StatefulServiceKind::PG_AUTO_ANALYZE),
        &client()));
    auto session = client().NewSession(context->GetClientDeadline());
    RETURN_NOT_OK(stateful_service::ResetPgAutoAnalyzeMutationCounts(
        table, *session, std::span(&table_id, 1)));

    return Status::OK();
  }

  Status RemoteExec(
      const PgRemoteExecRequestPB& req, PgRemoteExecResponsePB* resp,
      rpc::RpcContext* context) {
    const auto& target_uuid = req.tserver_uuid();
    auto remote_tservers = VERIFY_RESULT(tablet_server_.GetRemoteTabletServers());
    client::internal::RemoteTabletServerPtr remote_tserver;
    for (const auto& ts : remote_tservers) {
      if (ts->permanent_uuid() == target_uuid) {
        remote_tserver = ts;
        break;
      }
    }
    RSTATUS_DCHECK(
        remote_tserver, IllegalState,
        Format("Tserver $0 not found in live tserver list", target_uuid));

    RETURN_NOT_OK(remote_tserver->InitProxy(&client()));
    auto proxy = remote_tserver->proxy();
    rpc::RpcController controller;
    controller.set_deadline(context->GetClientDeadline());
    auto s = proxy->PgRemoteExec(req, resp, &controller);

    if (!s.ok() || resp->has_error()) {
      auto error_status = s.ok() ? StatusFromPB(resp->error().status()) : s;
      return error_status.CloneAndPrepend(Format(
          "Failed to execute remote pg query ($0) on tserver $1",
          req.query(), target_uuid));
    }

    if (resp->has_rows_sidecar()) {
      auto offset = controller.TransferSidecars(&context->sidecars());
      resp->set_rows_sidecar(narrow_cast<uint32_t>(resp->rows_sidecar() + offset));
    }

    return Status::OK();
  }

  #define PG_CLIENT_SESSION_METHOD_FORWARD(r, data, method) \
  Status method( \
      const YB_PG_CLIENT_METHOD_ARG(data, method, Request)& req, \
      YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, \
      rpc::RpcContext* context) { \
    return VERIFY_RESULT(GetSession(req))->method(req, resp, context); \
  }

  #define PG_CLIENT_SESSION_ASYNC_METHOD_TAG(r, data, method) \
  struct BOOST_PP_CAT(AsyncMethodTag, method) { \
    static constexpr std::string_view kName = BOOST_PP_STRINGIZE(method); \
    template <class Req, class Resp> \
    static void Call( \
        PgClientSession& session, const Req& req, Resp* resp, rpc::RpcContext&& context) { \
      PgSessionGuard guard; \
      session.method(req, resp, std::move(context), guard); \
    } \
  };

  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_ASYNC_METHOD_TAG, ~, PG_CLIENT_SESSION_ASYNC_METHODS)
  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_ASYNC_METHOD_TAG, ~, PG_CLIENT_SESSION_ASYNC_LW_METHODS)

  template <class Tag, class Req, class Resp>
  void RunAsyncMethodInSession(const Req& req, Resp* resp, rpc::RpcContext&& context) {
    if constexpr (Tag::kName == "AcquireObjectLock" || Tag::kName == "FinishTransaction") {
      auto session = DoGetSession(req.session_id());
      if (!session.ok()) {
        Respond(session.status(), resp, &context);
        return;
      }
      auto& pg_session = (**session).session();
      if constexpr (Tag::kName == "AcquireObjectLock") {
        pg_session.RunAcquireObjectLock(req, resp, std::move(context));
      } else {
        pg_session.RunFinishTransaction(req, resp, std::move(context));
      }
    } else {
      PostToSession(
          req, resp, std::move(context), /* wait_for_writes= */ false, [this](auto& holder) {
        auto session = this->GetSession(holder.req());
        if (!session.ok()) {
          Respond(session.status(), &holder.resp(), &holder.context());
          return;
        }
        // The method responds, maybe after the turn.
        const auto& req = holder.req();
        auto* resp = &holder.resp();
        Tag::Call(*(*session).operator->(), req, resp, std::move(holder.context()));
      });
    }
  }

  #define PG_CLIENT_SESSION_ASYNC_METHOD_FORWARD(r, data, method) \
  void method( \
      const YB_PG_CLIENT_METHOD_ARG(data, method, Request)& req, \
      YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, \
      rpc::RpcContext context) { \
    if (session_workers_) { \
      RunAsyncMethodInSession<BOOST_PP_CAT(AsyncMethodTag, method)>( \
          req, resp, std::move(context)); \
      return; \
    } \
    auto session = GetSession(req); \
    if (!session.ok()) { \
      Respond(session.status(), resp, &context); \
      return; \
    } \
    (*session)->method(req, resp, std::move(context), session->guard()); \
  }

  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_METHOD_FORWARD, BOOST_PP_NIL, PG_CLIENT_SESSION_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_METHOD_FORWARD, (LW), PG_CLIENT_SESSION_LW_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_ASYNC_METHOD_FORWARD, BOOST_PP_NIL, PG_CLIENT_SESSION_ASYNC_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      PG_CLIENT_SESSION_ASYNC_METHOD_FORWARD, (LW), PG_CLIENT_SESSION_ASYNC_LW_METHODS);

  size_t TEST_SessionsCount() {
    return session_registry_.Count();
  }

  std::optional<PgOid> TEST_SessionDatabaseOid(pid_t pid) {
    for (const auto& session_info : session_registry_.Snapshot()) {
      if (session_info->session().pid() == pid) {
        return session_info->session().TEST_database_oid();
      }
    }
    return std::nullopt;
  }

  std::optional<uint64_t> TEST_SessionId(pid_t pid) {
    for (const auto& session_info : session_registry_.Snapshot()) {
      if (session_info->session().pid() == pid) {
        return session_info->session().id();
      }
    }
    return std::nullopt;
  }

  std::unordered_map<PgOid, HybridTime> GetDatabasePins() {
    const uint64_t min_txn_age_micros =
        static_cast<uint64_t>(FLAGS_db_history_retention_pin_min_txn_age_sec) * 1000000;
    const auto now_micros = static_cast<uint64_t>(GetCurrentTimeMicros());

    struct DbPin {
      HybridTime read_time;
      pid_t pid;
    };
    std::unordered_map<PgOid, DbPin> db_pins;

    // Per-session pin HT is an atomic; we best-effort refresh it from the PG-published SHMEM
    // serial under a session try_lock. The snapshot may be slightly stale if a session is busy.
    for (const auto& session_info : session_registry_.Snapshot()) {
      const auto pin = session_info->session().GetDbHistoryRetentionPin();
      if (!pin.read_time.is_valid() || pin.db_oid == kPgInvalidOid) {
        continue;
      }
      const uint64_t pin_micros = pin.read_time.GetPhysicalValueMicros();
      if (now_micros <= pin_micros || now_micros - pin_micros < min_txn_age_micros) {
        continue;
      }
      auto [it, inserted] = db_pins.emplace(pin.db_oid, DbPin{pin.read_time, pin.pid});
      // Compare explicitly rather than via MakeAtMost so that pid tracks the winning read time.
      if (!inserted && pin.read_time < it->second.read_time) {
        it->second = DbPin{pin.read_time, pin.pid};
      }
    }

    if (!db_pins.empty() && ShouldLogDatabasePins()) {
      for (const auto& [db_oid, db_pin] : db_pins) {
        LOG(INFO) << "DB: " << db_oid << " retaining for: "
                  << MonoDelta::FromMicroseconds(
                         yb::make_signed(
                             now_micros - db_pin.read_time.GetPhysicalValueMicros()))
                         .ToPrettyString()
                  << " due to pid: " << db_pin.pid;
      }
    }

    std::unordered_map<PgOid, HybridTime> result;
    result.reserve(db_pins.size());
    for (const auto& [db_oid, db_pin] : db_pins) {
      result.emplace(db_oid, db_pin.read_time);
    }
    return result;
  }

  size_t TEST_ExchangeThreadPoolWorkersCreated() {
    return exchange_thread_pool_ ? exchange_thread_pool_->TEST_NumWorkersCreated() : 0;
  }

  void TEST_SetMockService(PgClientServiceMockImpl* mock) {
    session_context_.TEST_mock_service = mock;
  }

  PgTableCache& TEST_TableCache() { return table_cache_; }

 private:
  client::YBClient& client() { return *client_future_.get(); }

  bool ShouldLogDatabasePins() {
    const auto interval_sec = FLAGS_db_history_retention_pin_log_interval_sec;
    if (interval_sec <= 0) {
      return false;
    }
    const auto now = CoarseMonoClock::now();
    auto next = next_pin_log_time_.load(std::memory_order_acquire);
    return now >= next && next_pin_log_time_.compare_exchange_strong(
        next, now + interval_sec * 1s, std::memory_order_acq_rel);
  }

  template <class Req>
  Result<PgClientSessionLocker> GetSession(const Req& req) {
    return GetSession(req.session_id());
  }

  Result<PgClientSessionLocker> GetSession(uint64_t session_id) {
    auto session = VERIFY_RESULT(GetSessionAccessor(session_id, std::nullopt)).GetSessionNoWait();
    DCHECK(session);
    return std::move(*session);
  }

  Result<SessionInfoPtr> GetSessionInfo(
      uint64_t session_id, TouchSession touch = TouchSession::kTrue) {
    return session_registry_.Get(session_id, touch);
  }

  Status UnknownSessionStatus(uint64_t session_id) override {
    return STATUS(InvalidArgument,
        Format("Connection terminated unexpectedly due to unknown session $0", session_id),
        Slice(),
        PgsqlError(YBPgErrorCode::YB_PG_CONNECTION_DOES_NOT_EXIST));
  }

  void SessionShutdownStarted(const ClientSessionPtr& session) override {
    txn_snapshot_manager_.UnregisterAll(session->id());
  }

  void SessionsRemoved(std::vector<uint64_t>&& session_ids) override {
    auto cdc_service = tablet_server_.GetCDCService();
    // Only tablet servers have a CDC service; on master it is null.
    if (cdc_service) {
      cdc_service->DestroyVirtualWALBatchForCDC(session_ids);
    }
  }

  Result<LockablePgClientSessionPtr> DoGetSession(uint64_t session_id) {
    auto session_info = VERIFY_RESULT(GetSessionInfo(session_id));
    auto* session = &session_info->session();
    RETURN_NOT_OK(session->CheckSessionTxnNotAborted());
    return SharedField(std::move(session_info), session);
  }

  Result<SessionAccessor> GetSessionAccessor(
      uint64_t session_id,
      std::optional<PgRequestSequencer::SequenceNum> request_serial_no) override {
    return SessionAccessor::Make(VERIFY_RESULT(DoGetSession(session_id)), request_serial_no);
  }

  [[nodiscard]] client::YBTransactionPtr BuildTransaction(
      TxnAssignment* dest, IsDDL is_ddl, TransactionFullLocality locality,
      CoarseTimePoint deadline, client::ForceCreateTransaction force_create_txn) {
    auto watcher = std::make_shared<client::YBTransactionPtr>(
        transaction_pool_provider_().Take(locality, deadline, force_create_txn));
    dest->Assign(watcher, is_ddl);
    auto* txn = &**watcher;
    return {std::move(watcher), txn};
  }

  Result<std::unordered_set<uint32_t>> GetPgDatabaseOids() {
    LOG(INFO) << "Fetching set of database oids";
    auto namespaces = VERIFY_RESULT(
        client().ListNamespaces(client::IncludeNonrunningNamespaces::kFalse, YQL_DATABASE_PGSQL));
    std::unordered_set<uint32_t> result;
    for (const auto& ns : namespaces) {
      result.insert(VERIFY_RESULT(GetPgsqlDatabaseOid(ns.id.id())));
    }
    LOG(INFO) << "Successfully fetched " << result.size() << " database oids";
    return result;
  }

  void CheckObjectIdAllocators(const std::unordered_set<uint32_t>& db_oids) {
    std::lock_guard lock(mutex_);
    std::erase_if(
        reserved_oids_map_,
        [&db_oids](const auto& item) {
          const auto& [db_oid, _] = item;
          if (!db_oids.contains(db_oid)) {
            LOG(INFO) << "Erase PG object id allocator of database: " << db_oid;
            return true;
          }
          return false;
        });
  }

  void ScheduleCheckObjectIdAllocators() {
    LOG(INFO) << "ScheduleCheckObjectIdAllocators";
    check_object_id_allocators_.Schedule(
      [this](const Status& status) {
        if (!status.ok()) {
          LOG(INFO) << status;
          return;
        }
        auto db_oids = GetPgDatabaseOids();
        if (db_oids.ok()) {
          CheckObjectIdAllocators(*db_oids);
        } else {
          LOG(WARNING) << "Could not get the set of database oids: " << ResultToStatus(db_oids);
        }
        ScheduleCheckObjectIdAllocators();
      },
      std::chrono::seconds(FLAGS_check_pg_object_id_allocators_interval_secs));
  }

  const TabletServerIf& tablet_server_;
  std::shared_future<client::YBClient*> client_future_;
  const scoped_refptr<ClockBase> clock_;
  TransactionManagerProvider transaction_manager_provider_;
  TransactionPoolProvider transaction_pool_provider_;
  rpc::Messenger& messenger_;
  PgTableCache table_cache_;
  PgDbCache db_cache_;
  rw_spinlock mutex_;

  struct OidPrefetchChunk {
    uint32_t next_oid = kPgFirstNormalObjectId;
    uint32_t oid_count = 0;
    bool allocated_from_secondary_space = false;
    uint32_t oid_cache_invalidations_count = 0;
  };
  // Domain here is db_oid of namespace we are allocating OIDs for.
  std::unordered_map<uint32_t, OidPrefetchChunk> reserved_oids_map_ GUARDED_BY(mutex_);

  rpc::ScheduledTaskTracker check_object_id_allocators_;

  PgResponseCache response_cache_;

  PgSequenceCache sequence_cache_;

  const std::string instance_id_;
  // Set when FLAGS_pg_client_session_use_workers. Should outlive the sessions.
  std::unique_ptr<PgSessionWorkerPool> session_workers_;
  std::once_flag exchange_thread_pool_once_flag_;
  std::unique_ptr<YBThreadPool> exchange_thread_pool_;

  PgSharedMemoryPool shared_mem_pool_;

  std::array<rw_spinlock, 8> txns_assignment_mutexes_;
  TransactionBuilder transaction_builder_;
  YsqlAdvisoryLocksTable advisory_locks_table_;

  PgClientSessionContext session_context_;

  // Declared last of the members its sessions touch, because members are destroyed in reverse
  // declaration order and a session can outlive Shutdown() (see stopping_sessions_). As it dies a
  // PgClientSession returns a shared memory segment to shared_mem_pool_, reads session_context_,
  // and drops any catalog prefetch claim it still holds into response_cache_, whose Impl the
  // claim names by raw pointer, so the registry has to be destroyed before all three.
  SessionRegistry<SessionInfo> session_registry_;

  std::optional<cdc::CDCStateTable> cdc_state_table_;
  PgTxnSnapshotManager txn_snapshot_manager_;

  std::atomic<CoarseTimePoint> next_pin_log_time_{CoarseTimePoint::min()};
};

PgClientServiceImpl::PgClientServiceImpl(
    std::reference_wrapper<const TabletServerIf> tablet_server,
    const std::shared_future<client::YBClient*>& client_future,
    const scoped_refptr<ClockBase>& clock, TransactionManagerProvider transaction_manager_provider,
    TransactionPoolProvider transaction_pool_provider,
    const std::shared_ptr<MemTracker>& parent_mem_tracker,
    const scoped_refptr<MetricEntity>& entity, rpc::Messenger* messenger,
    const std::string& permanent_uuid, const server::ServerBaseOptions& tablet_server_opts,
    const TserverXClusterContextIf* xcluster_context,
    PgMutationCounter* pg_node_level_mutation_counter)
    : PgClientServiceIf(entity),
      impl_(new Impl(
          tablet_server, client_future, clock, std::move(transaction_manager_provider),
          std::move(transaction_pool_provider), messenger,
          xcluster_context, pg_node_level_mutation_counter, entity.get(), parent_mem_tracker,
          permanent_uuid, tablet_server_opts)) {}

PgClientServiceImpl::~PgClientServiceImpl() = default;

void PgClientServiceImpl::Perform(
    const PgPerformRequestMsg* req, PgPerformResponseMsg* resp, rpc::RpcContext context) {
  impl_->Perform(const_cast<PgPerformRequestMsg*>(req), resp, &context);
}

void PgClientServiceImpl::InvalidateTableCache(
    const std::optional<PgTableCacheInvalidationFilter>& filter) {
  impl_->InvalidateTableCache(filter);
}

void PgClientServiceImpl::BumpDatabaseSequenceCacheEpoch(PgOid db_oid) {
  impl_->BumpDatabaseSequenceCacheEpoch(db_oid);
}

Result<PgTxnSnapshot> PgClientServiceImpl::GetLocalPgTxnSnapshot(
    const PgTxnSnapshotLocalId& snapshot_id) {
  return impl_->GetLocalPgTxnSnapshot(snapshot_id);
}

Status PgClientServiceImpl::CheckSessionTxnNotAborted(uint64_t session_id) {
  return impl_->CheckSessionTxnNotAborted(session_id);
}

std::unordered_map<PgOid, HybridTime> PgClientServiceImpl::GetDatabasePins() {
  return impl_->GetDatabasePins();
}

size_t PgClientServiceImpl::TEST_SessionsCount() { return impl_->TEST_SessionsCount(); }

std::optional<PgOid> PgClientServiceImpl::TEST_SessionDatabaseOid(pid_t pid) {
  return impl_->TEST_SessionDatabaseOid(pid);
}

std::optional<uint64_t> PgClientServiceImpl::TEST_SessionId(pid_t pid) {
  return impl_->TEST_SessionId(pid);
}

size_t PgClientServiceImpl::TEST_ExchangeThreadPoolWorkersCreated() {
  return impl_->TEST_ExchangeThreadPoolWorkersCreated();
}

void PgClientServiceImpl::TEST_SetMockService(PgClientServiceMockImpl* mock) {
  impl_->TEST_SetMockService(mock);
}

PgTableCache& PgClientServiceImpl::TEST_TableCache() { return impl_->TEST_TableCache(); }

void PgClientServiceImpl::Shutdown() { impl_->Shutdown(); }

#define YB_PG_CLIENT_METHOD_DEFINE(r, data, method) \
void PgClientServiceImpl::method( \
    const YB_PG_CLIENT_METHOD_ARG(data, method, Request)* req, \
    YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, \
    rpc::RpcContext context) { \
  if constexpr (RunsInBlockingThread(BOOST_PP_STRINGIZE(method))) { \
    if (impl_->use_session_workers()) { \
      constexpr auto kWaitForWrites = \
          std::string_view(BOOST_PP_STRINGIZE(method)) == "RollbackToSubTransaction"; \
      impl_->PostToSession(*req, resp, std::move(context), kWaitForWrites, [this](auto& holder) { \
        Respond(impl_->method(holder.req(), &holder.resp(), &holder.context()), \
                &holder.resp(), &holder.context()); \
      }); \
      return; \
    } \
  } \
  Respond(impl_->method(*req, resp, &context), resp, &context); \
}

#define YB_PG_CLIENT_ASYNC_METHOD_DEFINE(r, data, method) \
void PgClientServiceImpl::method( \
    const YB_PG_CLIENT_METHOD_ARG(data, method, Request)* req, \
    YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, \
    rpc::RpcContext context) { \
  impl_->method(*req, resp, std::move(context)); \
}

#define YB_PG_CLIENT_TRIVIAL_METHOD_DEFINE(r, data, method) \
Result<BOOST_PP_CAT(BOOST_PP_CAT(Pg, method), ResponsePB)> PgClientServiceImpl::method( \
    const BOOST_PP_CAT(BOOST_PP_CAT(Pg, method), RequestPB)& req, \
    CoarseTimePoint deadline) { \
  return impl_->method(req, deadline); \
}

BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DEFINE, BOOST_PP_NIL, YB_PG_CLIENT_METHODS);
BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DEFINE, (LW), YB_PG_CLIENT_LW_METHODS);
BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_ASYNC_METHOD_DEFINE, BOOST_PP_NIL, YB_PG_CLIENT_ASYNC_METHODS);
BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_ASYNC_METHOD_DEFINE, (LW), YB_PG_CLIENT_ASYNC_LW_METHODS);
BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_TRIVIAL_METHOD_DEFINE, ~, YB_PG_CLIENT_TRIVIAL_METHODS);

CoarseTimePoint PgClientMockCallContext::GetClientDeadline() const {
  return rpc ? rpc->GetClientDeadline() : deadline;
}

void PgClientMockCallContext::CloseConnection() {
  CHECK(rpc) << "CloseConnection is only supported for network RPCs";
  rpc->CloseConnection();
}

PgClientServiceMockImpl::PgClientServiceMockImpl(
    const scoped_refptr<MetricEntity>& entity, PgClientServiceIf* impl)
    : PgClientServiceIf(entity), impl_(impl) {}

PgClientServiceMockImpl::Handle PgClientServiceMockImpl::SetMock(
    const std::string& method, SharedFunctor&& mock) {
  {
    std::lock_guard lock(mutex_);
    mocks_[method] = mock;
  }

  return Handle{std::move(mock)};
}

void PgClientServiceMockImpl::UnsetMock(const std::string& method) {
  std::lock_guard lock(mutex_);
  auto it = mocks_.find(method);
  if (it == mocks_.end()) {
    LOG(WARNING) << "No mock found for method: " << method;
    return;
  }

  LOG(INFO) << "Resetting mock for method: " << method;
  mocks_.erase(it);
}

Result<bool> PgClientServiceMockImpl::DispatchMock(
    const std::string& method, const void* req, void* resp, PgClientMockCallContext* context) {
  SharedFunctor mock;
  {
    SharedLock lock(mutex_);
    auto it = mocks_.find(method);
    if (it != mocks_.end()) {
      mock = it->second.lock();
    }
  }

  if (PREDICT_TRUE((!mock))) {
    return false;
  }

  RETURN_NOT_OK((*mock)(req, resp, context));
  return true;
}

#define YB_PG_CLIENT_MOCK_METHOD_DEFINE(r, data, method) \
  void PgClientServiceMockImpl::method( \
      const YB_PG_CLIENT_METHOD_ARG(data, method, Request)* req, \
      YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, rpc::RpcContext context) { \
    PgClientMockCallContext mock_ctx{ \
        .deadline = context.GetClientDeadline(), \
        .rpc = &context, \
    }; \
    auto before_result = DispatchMock( \
        BOOST_PP_STRINGIZE(BOOST_PP_CAT(method, Before)), req, resp, &mock_ctx); \
    if (!before_result.ok()) { \
      Respond(ResultToStatus(before_result), resp, &context); \
      return; \
    } \
    auto result = DispatchMock(BOOST_PP_STRINGIZE(method), req, resp, &mock_ctx); \
    if (!result.ok() || *result) { \
      Respond(ResultToStatus(result), resp, &context); \
      return; \
    } \
    impl_->method(req, resp, std::move(context)); \
  }

template <class Req, class Resp>
auto MakeSharedFunctor(
    const std::function<Status(const Req*, Resp*, PgClientMockCallContext*)>& func) {
  return std::make_shared<PgClientServiceMockImpl::Functor>(
      [func](const void* req, void* resp, PgClientMockCallContext* context) {
        return func(pointer_cast<const Req*>(req), pointer_cast<Resp*>(resp), context);
      });
}

#define YB_PG_CLIENT_MOCK_METHOD_SETTER_DEFINE(r, data, method) \
  PgClientServiceMockImpl::Handle BOOST_PP_CAT(PgClientServiceMockImpl::Mock, method)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, \
          PgClientMockCallContext*)>& mock) { \
    return SetMock(BOOST_PP_STRINGIZE(method), MakeSharedFunctor(mock)); \
  }

BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_MOCK_METHOD_DEFINE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_MOCK_METHOD_DEFINE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    YB_PG_CLIENT_MOCK_METHOD_SETTER_DEFINE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    YB_PG_CLIENT_MOCK_METHOD_SETTER_DEFINE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);

#define YB_PG_CLIENT_MOCK_BEFORE_SETTER_DEFINE(r, data, method) \
  PgClientServiceMockImpl::Handle BOOST_PP_CAT(BOOST_PP_CAT( \
      PgClientServiceMockImpl::Mock, method), Before)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, PgClientMockCallContext*)>& before) { \
    return SetMock( \
        BOOST_PP_STRINGIZE(BOOST_PP_CAT(method, Before)), MakeSharedFunctor(before)); \
  }

BOOST_PP_SEQ_FOR_EACH(
    YB_PG_CLIENT_MOCK_BEFORE_SETTER_DEFINE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    YB_PG_CLIENT_MOCK_BEFORE_SETTER_DEFINE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);

#define YB_PG_CLIENT_MOCK_AFTER_SETTER_DEFINE(r, data, method) \
  PgClientServiceMockImpl::Handle BOOST_PP_CAT(BOOST_PP_CAT( \
      PgClientServiceMockImpl::Mock, method), After)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, PgClientMockCallContext*)>& after) { \
    return SetMock( \
        BOOST_PP_STRINGIZE(BOOST_PP_CAT(method, After)), MakeSharedFunctor(after)); \
  }

BOOST_PP_SEQ_FOR_EACH(
    YB_PG_CLIENT_MOCK_AFTER_SETTER_DEFINE, (LW), YB_PG_CLIENT_AFTER_MOCKABLE_LW_METHODS);

}  // namespace yb::tserver
