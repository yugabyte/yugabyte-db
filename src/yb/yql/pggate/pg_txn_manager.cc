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

#include "yb/yql/pggate/pg_txn_manager.h"

#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/tuple/tuple.hpp>

#include "yb/common/common.pb.h"
#include "yb/common/row_mark.h"
#include "yb/common/transaction_priority.h"

#include "yb/docdb/object_lock_shared_state.h"

#include "yb/gutil/casts.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/pg_client.messages.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/atomic.h"
#include "yb/util/debug-util.h"
#include "yb/util/flags.h"
#include "yb/util/flags/flag_tags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

#include "yb/yql/pggate/pggate_flags.h"
#include "yb/yql/pggate/pggate.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_pggate.h"

DEFINE_UNKNOWN_bool(use_node_hostname_for_local_tserver, false,
    "Connect to local t-server by using host name instead of local IP");

DEFINE_NON_RUNTIME_bool(ysql_rc_force_pick_read_time_on_pg_client, false,
                        "When resetting read time for a statement in Read Commited isolation level,"
                        " pick read time on the PgClientService instead of allowing the tserver to"
                        " pick one.");
TAG_FLAG(ysql_rc_force_pick_read_time_on_pg_client, advanced);

DEFINE_RUNTIME_PG_FLAG(bool, yb_follower_reads_behavior_before_fixing_20482, false,
    "Controls whether ysql follower reads that is enabled inside a transaction block "
    "should take effect in the same transaction or not. Prior to fixing #20482 the "
    "behavior was that the change does not affect the current transaction but only "
    "affects subsequent transactions. The flag is intended to be used if there is "
    "a customer who relies on the old behavior.");
TAG_FLAG(ysql_yb_follower_reads_behavior_before_fixing_20482, advanced);

// A macro for logging the function name and the state of the current transaction.
// This macro is not enclosed in do { ... } while (true) because we want to be able to write
// additional information into the same log message.
#define VLOG_TXN_STATE(vlog_level) \
    VLOG(vlog_level) << __func__ << ": " << TxnStateDebugStr() \
                     << "; query: { " << ::yb::pggate::GetDebugQueryString(pg_callbacks_) << " }; "

DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(disable_global_object_locks);

namespace {

// Local copies that can be modified.
uint64_t txn_priority_highpri_upper_bound = yb::kHighPriTxnUpperBound;
uint64_t txn_priority_highpri_lower_bound = yb::kHighPriTxnLowerBound;

uint64_t txn_priority_regular_upper_bound = yb::kRegularTxnUpperBound;
uint64_t txn_priority_regular_lower_bound = yb::kRegularTxnLowerBound;

// Converts double value in range 0..1 to uint64_t value in range [minValue, maxValue]
uint64_t ConvertBound(long double value, uint64_t minValue, uint64_t maxValue) {
  if (value <= 0.0) {
    return minValue;
  }

  if (value >= 1.0) {
    return maxValue;
  }

  return minValue + value * (maxValue - minValue);
}

uint64_t ConvertRegularPriorityTxnBound(double value) {
  return ConvertBound(value, yb::kRegularTxnLowerBound, yb::kRegularTxnUpperBound);
}

uint64_t ConvertHighPriorityTxnBound(double value) {
  return ConvertBound(value, yb::kHighPriTxnLowerBound, yb::kHighPriTxnUpperBound);
}

// Convert uint64_t value in range [minValue, maxValue] to double value in range 0..1
double ToTxnPriority(uint64_t value, uint64_t minValue, uint64_t maxValue) {
  if (value <= minValue) {
    return 0.0;
  }

  if (value >= maxValue) {
    return 1.0;
  }

  return static_cast<double>(value - minValue) / (maxValue - minValue);
}

} // namespace

extern "C" {

void YBCAssignTransactionPriorityLowerBound(double newval, void* extra) {
  txn_priority_regular_lower_bound = ConvertRegularPriorityTxnBound(newval);
  txn_priority_highpri_lower_bound = ConvertHighPriorityTxnBound(newval);
  // YSQL layer checks (guc.c) should ensure this.
  DCHECK_LE(txn_priority_regular_lower_bound, txn_priority_regular_upper_bound);
  DCHECK_LE(txn_priority_highpri_lower_bound, txn_priority_highpri_upper_bound);
  DCHECK_LE(txn_priority_regular_lower_bound, txn_priority_highpri_lower_bound);
}

void YBCAssignTransactionPriorityUpperBound(double newval, void* extra) {
  txn_priority_regular_upper_bound = ConvertRegularPriorityTxnBound(newval);
  txn_priority_highpri_upper_bound = ConvertHighPriorityTxnBound(newval);
  // YSQL layer checks (guc.c) should ensure this.
  DCHECK_LE(txn_priority_regular_lower_bound, txn_priority_regular_upper_bound);
  DCHECK_LE(txn_priority_highpri_lower_bound, txn_priority_highpri_upper_bound);
  DCHECK_LE(txn_priority_regular_upper_bound, txn_priority_highpri_lower_bound);
}

} // namespace

namespace yb::pggate {
namespace {

tserver::ReadTimeManipulation GetActualReadTimeManipulator(
    IsolationLevel isolation_level, tserver::ReadTimeManipulation manipulator,
    std::optional<ReadTimeAction> read_time_action) {
  if (isolation_level == IsolationLevel::SERIALIZABLE_ISOLATION) {
    return manipulator;
  }
  const auto ensure_read_time =
      read_time_action && (*read_time_action) == ReadTimeAction::ENSURE_IS_SET;
  switch (manipulator) {
    case tserver::ReadTimeManipulation::NONE:
      return ensure_read_time
          ? tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET : manipulator;

    case tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET:
      return manipulator;

    case tserver::ReadTimeManipulation::ReadTimeManipulation_INT_MIN_SENTINEL_DO_NOT_USE_:
    case tserver::ReadTimeManipulation::ReadTimeManipulation_INT_MAX_SENTINEL_DO_NOT_USE_:
      break;
  }
  FATAL_INVALID_ENUM_VALUE(tserver::ReadTimeManipulation, manipulator);
}

} // namespace

DEPRECATE_FLAG(int32, pg_yb_session_timeout_ms, "02_2024");

PgTxnManager::ReadTimeSerialNo::ReadTimeSerialNo(std::atomic<uint64_t>& next_read_time_serial_no)
    : next_read_time_serial_no_(next_read_time_serial_no),
      read_time_(0),
      min_read_time_(0),
      max_read_time_(0) {
}

void PgTxnManager::ReadTimeSerialNo::Set(uint64_t read_time_serial_no) {
  read_time_ = min_read_time_ = max_read_time_ = read_time_serial_no;
}

uint64_t PgTxnManager::ReadTimeSerialNo::NextReadTimeSerialNo() {
  // fetch_add returns the previous value, so the first allocated serial number is 1. This matches
  // the historical behaviour where read time serial numbers started from 1.
  return next_read_time_serial_no_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void PgTxnManager::ReadTimeSerialNo::StartTxn(
    bool preserve_read_time_history, YbcReadPointHandle catalog_read_time_serial_no) {
  VLOG_WITH_FUNC(4)
      << "min_read_time=" << min_read_time_
      << " , preserve_read_time_history=" << preserve_read_time_history;
  IncReadTime();
  if (!preserve_read_time_history) {
    min_read_time_ = read_time_;
    if (!YBCIsLegacyModeForCatalogOps() && catalog_read_time_serial_no &&
        catalog_read_time_serial_no < min_read_time_) {
      min_read_time_ = catalog_read_time_serial_no;
    }
    VLOG_WITH_FUNC(4) << "Updated min_read_time_ to: " << min_read_time_;
  }
}

void PgTxnManager::ReadTimeSerialNo::IncReadTime() {
  read_time_ = max_read_time_ = NextReadTimeSerialNo();
  VLOG(4) << "IncReadTime to " << max_read_time_;
}

void PgTxnManager::ReadTimeSerialNo::IncMaxReadTime() {
  max_read_time_ = NextReadTimeSerialNo();
  VLOG(4) << "IncMaxReadTime to " << max_read_time_;
}

Status PgTxnManager::ReadTimeSerialNo::RestoreReadTime(uint64_t read_time_serial_no) {
  RSTATUS_DCHECK(
      read_time_serial_no <= max_read_time_ && read_time_serial_no >= min_read_time_, IllegalState,
      "Bad read time serial no $0 while [$1, $2] is expected", read_time_serial_no, min_read_time_,
      max_read_time_);
  read_time_ = read_time_serial_no;
  return Status::OK();
}

#ifndef NDEBUG
void PgTxnManager::DEBUG_UpdateLastObjectLockingInfo() {
  debug_last_object_locking_txn_serial_ = txn_state().txn_serial_no;
}

void PgTxnManager::DEBUG_CheckOptionsForPerform(
    const tserver::PgPerformOptionsPB& options) const {
  // Functions like YBCheckSharedCatalogCacheVersion, being executed outside scope of a
  // transaction block seem to issue custom selects on pg_yb_catalog_version table using
  // YBCPgNewSelect, skipping object locks. Skip the assertion for such cases for now.
  if (!UsingObjectLocksLocally() || options.ddl_mode() ||
      options.use_legacy_catalog_session() || options.yb_non_ddl_txn_for_sys_tables_allowed() ||
      YBCIsInitDbModeEnvVarSet() || !YBCIsLegacyModeForCatalogOps()) {
    return;
  }
  LOG_IF(DFATAL, debug_last_object_locking_txn_serial_ != txn_state().txn_serial_no)
      << "txn state: " << TxnStateDebugStr()
      << ", last object locking txn serial: " << debug_last_object_locking_txn_serial_
      << ", query: {" << ::yb::pggate::GetDebugQueryString(pg_callbacks_) << "}";
}
#endif

// Object locks acquired by the current transaction, so that a repeated request for a lock that is
// already held can skip both the shared memory fastpath and the RPC. Postgres re-requests a lock
// each time it re-opens a relation, since LockRelease drops postgres' local lock entry while DocDB
// holds the lock until the transaction ends or the subtransaction is rolled back.
//
// Only weak (fastpath eligible) locks of the regular transaction are tracked. Each lock maps to the
// first subtransaction that acquired it, which DocDB holds the lock under. DocDB only releases it
// when that exact subtransaction is rolled back or the transaction ends. Rolling back a subtxn
// erases the locks of all subtransactions with a greater or equal id, and all locks are cleared
// when the transaction ends or the tserver is asked to restart it.
//
// If the transaction is aborted on the DocDB side, its lock owner registration is cleared, which
// disables the shared state, and the locks are dropped the next time they are looked up. This
// assumes the tserver doesn't register a new transaction for the session within the same postgres
// transaction without pggate clearing the locks first, which holds for transaction restarts and
// recreation (see RestartTransaction and ResetSession).
class PgTxnManager::HeldObjectLocks {
 public:
  [[nodiscard]] bool empty() const { return entries_.empty(); }
  [[nodiscard]] size_t size() const { return entries_.size(); }

  [[nodiscard]] bool Contains(
      const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type) const {
    const auto& by_lock = entries_.get<ByLockTag>();
    return by_lock.find(boost::make_tuple(
               lock_id.db_oid, lock_id.relation_oid, lock_id.object_oid, lock_id.object_sub_oid,
               lock_type)) != by_lock.end();
  }

  // Keeps the existing entry if the lock is already recorded.
  void Add(const docdb::ObjectLockFastpathRequest& request) { entries_.insert(request); }

  void EraseStartingFromSubTransaction(SubTransactionId subtxn_id) {
    auto& by_subtxn = entries_.get<BySubTransactionTag>();
    by_subtxn.erase(by_subtxn.lower_bound(subtxn_id), by_subtxn.end());
  }

  void Clear() { entries_.clear(); }

 private:
  using Request = docdb::ObjectLockFastpathRequest;

  struct ByLockTag;
  struct BySubTransactionTag;

  boost::multi_index_container<
      Request,
      boost::multi_index::indexed_by<
          // Unique on the lock, i.e. all fields except subtxn_id.
          boost::multi_index::hashed_unique<
              boost::multi_index::tag<ByLockTag>,
              boost::multi_index::composite_key<
                  Request,
                  boost::multi_index::member<Request, uint32_t, &Request::database_oid>,
                  boost::multi_index::member<Request, uint32_t, &Request::relation_oid>,
                  boost::multi_index::member<Request, uint32_t, &Request::object_oid>,
                  boost::multi_index::member<Request, uint32_t, &Request::object_sub_oid>,
                  boost::multi_index::member<
                      Request, docdb::ObjectLockFastpathLockType, &Request::lock_type>>>,
          boost::multi_index::ordered_non_unique<
              boost::multi_index::tag<BySubTransactionTag>,
              boost::multi_index::member<Request, SubTransactionId, &Request::subtxn_id>>>>
      entries_;
};

PgTxnManager::PgTxnManager(
    PgClient* client, YbcPgCallbacks pg_callbacks, bool backend_should_take_object_locks,
    std::atomic<uint64_t>& next_read_time_serial_no)
    : client_(client),
      serial_no_(next_read_time_serial_no),
      pg_callbacks_(pg_callbacks),
      backend_should_take_object_locks_(backend_should_take_object_locks),
      held_object_locks_(std::make_unique<HeldObjectLocks>()) {}

bool PgTxnManager::UsingObjectLocksGloballyForCurrentTxn() const {
  // Computed rather than latched. It cannot change under an open transaction: the gflags are fixed
  // for the process, YBCIsObjectLockingLatchedForCurrTxn() is a snapshot PG takes once per
  // transaction, and the one per-statement input, the autonomous DDL check in
  // UsingObjectLocksLocally(), cannot change the result. With disable_global_object_locks true the
  // result is false with or without it. Otherwise a transaction that latched the flag on runs its
  // DDLs inside itself, so the check never fires.
  VLOG_WITH_FUNC(1) << "object locks: " << UsingObjectLocksLocally()
                    << " global locks disabled: " << FLAGS_disable_global_object_locks
                    << " latched: " << YBCIsObjectLockingLatchedForCurrTxn();
  return UsingObjectLocksLocally() && !FLAGS_disable_global_object_locks &&
         YBCIsObjectLockingLatchedForCurrTxn();
}

// An autonomous DDL, which a transaction without global object locks runs in a separate DDL
// transaction, takes no object locks. It also does not refresh its catalog cache on a new lock: it
// reads the catalog at its own DDL transaction's read time, so a refresh would record the new
// catalog version with entries from before it.
bool PgTxnManager::UsingObjectLocksLocally() const {
  // A transaction that reads the catalog as of yb_read_time takes none either (#34349, #29466).
  return backend_should_take_object_locks_ && FLAGS_enable_object_locking_for_table_locks &&
         !IsDdlModeWithSeparateTransaction() && !YBCIsHistoricalCatalogReadForCurrTxn();
}

PgTxnManager::~PgTxnManager() = default;

void PgTxnManager::Shutdown() {
  // Abort the transaction before the transaction manager gets destroyed.
  WARN_NOT_OK(ExitSeparateDdlTxnModeWithAbort(),
              "Failed to abort separate DDL transaction during shutdown");
  WARN_NOT_OK(AbortPlainTransaction(), "Failed to abort plain transaction during shutdown");
}

Status PgTxnManager::BeginTransaction(int64_t start_time, uint64_t origination_time) {
  VLOG_TXN_STATE(2);
  pg_txn_start_us_ = start_time;
  origination_time_ = origination_time;
  client_->SetOriginationHt(GetOriginationHt());
  // NOTE: Do not reset in_txn_blk_ when restarting txns internally
  // (i.e., via PgTxnManager::RecreateTransaction).
  in_txn_blk_ = false;
  ResetSession();
  return Status::OK();
}

Status PgTxnManager::RecreateTransaction(SetupPerformOptionsAccessorTag tag) {
  VLOG_TXN_STATE(2);
  ResetSession();
  return ResultToStatus(RestartTransactionForRetry(tag, RetryRequestPB::DEFAULT));
}

PgIsolationLevel PgTxnManager::GetPgIsolationLevel() const {
  return static_cast<PgIsolationLevel>(txn_state().pg_isolation_level);
}

Status PgTxnManager::SetEnableTracing(bool tracing) {
  enable_tracing_ = tracing;
  return Status::OK();
}

void PgTxnManager::UpdateFollowerReadsConfig(
    bool enable_follower_reads, int32_t session_staleness) {
  VLOG_TXN_STATE(2) << (enable_follower_reads ? "Enabling follower reads "
                                              : "Disabling follower reads ")
                    << " with staleness " << session_staleness << " ms";
  follower_read_staleness_ms_ =
      enable_follower_reads ? std::optional<uint64_t>(session_staleness) : std::nullopt;
}

bool PgTxnManager::UsesFollowerReads() const {
  return follower_read_staleness_ms_ && txn_state().read_only;
}

Status PgTxnManager::SetInTxnBlock(bool in_txn_blk) {
  in_txn_blk_ = in_txn_blk;
  VLOG_WITH_FUNC(2) << (in_txn_blk ? "In " : "Not in ") << "txn block.";
  return Status::OK();
}

Status PgTxnManager::SetReadOnlyStmt(bool read_only_stmt) {
  read_only_stmt_ = read_only_stmt;
  VLOG_WITH_FUNC(2)
    << "Executing a " << (read_only_stmt ? "read only " : "read/write ")
    << "stmt.";
  return Status::OK();
}

uint64_t PgTxnManager::NewPriority(YbcTxnPriorityRequirement txn_priority_requirement) {
  VLOG(1) << "txn_priority_requirement: " << txn_priority_requirement
          << " txn_priority_highpri_lower_bound: " << txn_priority_highpri_lower_bound
          << " txn_priority_highpri_upper_bound: " << txn_priority_highpri_upper_bound
          << " txn_priority_regular_lower_bound: " << txn_priority_regular_lower_bound
          << " txn_priority_regular_upper_bound: " << txn_priority_regular_upper_bound;
  if (txn_priority_requirement == kHighestPriority) {
    return yb::kHighPriTxnUpperBound;
  }

  if (txn_priority_requirement == kLowestPriority) {
    // Ignores the priority bound GUCs on purpose: must stay below every other priority, including
    // the regular range.
    return yb::kRegularTxnLowerBound;
  }

  if (txn_priority_requirement == kHigherPriorityRange) {
    return RandomUniformInt(txn_priority_highpri_lower_bound,
                            txn_priority_highpri_upper_bound);
  }
  return RandomUniformInt(txn_priority_regular_lower_bound,
                          txn_priority_regular_upper_bound);
}

Status PgTxnManager::CalculateIsolation(
    bool read_only_op, YbcTxnPriorityRequirement txn_priority_requirement,
    IsLocalObjectLockOp is_local_object_lock_op) {
  const auto needs = VERIFY_RESULT(GetOperationNeeds(
      read_only_op, txn_priority_requirement, is_local_object_lock_op));
  pg_callbacks_.RecordTxnOperation(&needs);
  if (needs.start_transaction) {
    ResetSession();
  }
  return Status::OK();
}

Result<YbcPgTxnOpNeeds> PgTxnManager::GetOperationNeeds(
    bool read_only_op, YbcTxnPriorityRequirement txn_priority_requirement,
    IsLocalObjectLockOp is_local_object_lock_op) const {
  YbcPgTxnOpNeeds needs = {};
  if (YBCIsDdlTransactionBlockEnabled() ? IsDdlModeWithSeparateTransaction() : IsDdlMode()) {
    VLOG_TXN_STATE(2);
    needs.set_priority = true;
    needs.priority = NewPriority(txn_priority_requirement);
    return needs;
  }

  VLOG_TXN_STATE(2);
  const auto& state = txn_state();
  if (!state.in_progress) {
    needs.start_transaction = true;
    return needs;
  }

  needs.is_write = !read_only_op && !is_local_object_lock_op;

  const auto pg_isolation_level = GetPgIsolationLevel();
  // Force use of a docdb distributed txn for YSQL read only transactions involving savepoints when
  // the transaction takes object locks (only for isolation != read committed case).
  //
  // TODO(table-locks): Need to explicitly handle READ_COMMITTED case since YSQL internally bumps up
  // subtxn id for every statement. Else, every RC read-only txn would burn a docdb txn.
  if (UsingObjectLocksLocally() &&
      state.active_sub_transaction_id > kMinSubTransactionId &&
      pg_isolation_level != PgIsolationLevel::READ_COMMITTED) {
    read_only_op = false;
  }

  // Using the pg isolation level, read_only, and deferrable, determine the effective isolation
  // level to use at the DocDB layer, and the "deferrable" flag.
  //
  // Effective isolation means that sometimes SERIALIZABLE reads are internally executed as snapshot
  // isolation reads. This way we don't have to write read intents and we get higher peformance.
  // The resulting execution is still serializable: the order of transactions is the order of
  // timestamps, i.e. read timestamps (for read-only transactions executed at snapshot isolation)
  // and commit timestamps of serializable transactions.
  //
  // The "deferrable" flag that in SERIALIZABLE DEFERRABLE READ ONLY mode we will choose the read
  // timestamp as global_limit to avoid the possibility of read restarts. This results in waiting
  // out the maximum clock skew and is appropriate for non-latency-sensitive operations.

  const IsolationLevel docdb_isolation =
      (pg_isolation_level == PgIsolationLevel::SERIALIZABLE) && !state.read_only
          ? IsolationLevel::SERIALIZABLE_ISOLATION
          : (pg_isolation_level == PgIsolationLevel::READ_COMMITTED
              ? IsolationLevel::READ_COMMITTED
              : IsolationLevel::SNAPSHOT_ISOLATION);

  VLOG_TXN_STATE(2) << "DocDB isolation level: " << IsolationLevel_Name(docdb_isolation);

  const auto isolation_level = GetIsolationLevel();
  if (isolation_level != IsolationLevel::NON_TRANSACTIONAL) {
    // Sanity check: query layer should ensure that this does not happen.
    if (isolation_level != docdb_isolation) {
      return STATUS_FORMAT(
          IllegalState,
          "Attempt to change effective isolation from $0 to $1 in the middle of a transaction. "
          "Postgres-level isolation: $2; read_only: $3.",
          isolation_level, IsolationLevel_Name(docdb_isolation), pg_isolation_level,
          state.read_only);
    }
    return needs;
  }
  auto skip_picking_isolation_level = read_only_op &&
      (docdb_isolation == IsolationLevel::SNAPSHOT_ISOLATION ||
       docdb_isolation == IsolationLevel::READ_COMMITTED);
  skip_picking_isolation_level |= is_local_object_lock_op;
  if (!skip_picking_isolation_level || (YBCIsDdlTransactionBlockEnabled() && IsDdlMode())) {
    if (IsDdlMode()) {
      DCHECK(YBCIsDdlTransactionBlockEnabled())
          << "Unexpected DDL state found in plain transaction";
    }

    if (!state.use_saved_priority && !state.has_priority) {
      needs.set_priority = true;
      needs.priority = NewPriority(txn_priority_requirement);
    }
    needs.set_docdb_isolation = true;
    needs.docdb_isolation_level = docdb_isolation;

    VLOG_TXN_STATE(2) << "effective isolation level: " << IsolationLevel_Name(docdb_isolation)
                      << " new priority: "
                      << (needs.set_priority ? std::to_string(needs.priority) : "none");
  }
  // Else, preserve the DocDB isolation level as NON_TRANSACTIONAL.
  return needs;
}

Status PgTxnManager::RestartTransaction(SetupPerformOptionsAccessorTag tag) {
  // The tserver releases all object locks of the transaction when it restarts it.
  ClearHeldObjectLocks();
  CapRetryReadLimits(VERIFY_RESULT(
      RestartTransactionForRetry(tag, RetryRequestPB::REPLACE_DIST_TRANSACTION_ONLY)));
  return Status::OK();
}

Result<tserver::PgRestartTransactionForRetryResponsePB> PgTxnManager::RestartTransactionForRetry(
    SetupPerformOptionsAccessorTag tag, RetryRequestPB::Kind kind) {
  tserver::PgPerformOptionsPB options;
  if (kind == RetryRequestPB::DEFAULT) {
    RETURN_NOT_OK(SetupPerformOptions(
        tag, options, NonTransactionalWrites::kFalse, /* read_time_action= */ {},
        SkipReadTimeOptions::kTrue));
  }
  return client_->RestartTransactionForRetry(&options, kind);
}

void PgTxnManager::CapRetryReadLimits(const tserver::PgRestartTransactionForRetryResponsePB& resp) {
  read_restart_retry_in_progress_ = true;
  const auto global_limit = HybridTime::FromPB(resp.global_limit_ht());
  if (!global_limit) {
    return;
  }
  if (!retry_global_limit_cap_ || global_limit < retry_global_limit_cap_) {
    retry_global_limit_cap_ = global_limit;
  }
  for (const auto& [tablet, local_limit] : resp.local_limits()) {
    auto [it, inserted] = retry_local_limit_caps_.insert({tablet, local_limit});
    if (!inserted) {
      it->second = std::min(it->second, local_limit);
    }
  }
}

void PgTxnManager::ResetRetryReadLimitCaps() {
  retry_global_limit_cap_ = HybridTime::kInvalid;
  retry_local_limit_caps_.clear();
  read_restart_retry_in_progress_ = false;
}

// Reset to a new read point. This corresponds to a new latest snapshot.
Status PgTxnManager::ResetTransactionReadPoint(bool is_catalog_snapshot) {
  VLOG_WITH_FUNC(4);
  if (is_catalog_snapshot) {
    // For a new catalog snapshot, create a new read time serial number but do not switch
    // to it yet. Switching to it will happen via PgSession::UpdateReadPointForCatalogOps()
    // when catalog operations are performed.
    //
    // NOTE: If YBCIsLegacyModeForCatalogOps() is true, we will not arrive here for
    // catalog snapshots.
    serial_no_.IncMaxReadTime();
  } else {
    // For transaction snapshots, create and switch to the new read time serial number.
    // Leaving it upto the caller would have worked too, but this is how it has been, so not
    // changing it now.
    serial_no_.IncReadTime();
  }

  if (GetPgIsolationLevel() != PgIsolationLevel::READ_COMMITTED) {
    return Status::OK();
  }
  if (PREDICT_FALSE(FLAGS_ysql_rc_force_pick_read_time_on_pg_client) && !is_catalog_snapshot) {
    read_point_picked_now_ = serial_no_.read_time();
  }
  read_time_manipulation_ = PREDICT_FALSE(FLAGS_ysql_rc_force_pick_read_time_on_pg_client)
      ? tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET
      : tserver::ReadTimeManipulation::NONE;
  return Status::OK();
}

Status PgTxnManager::EnsureReadPoint() {
  read_point_picked_now_ = serial_no_.read_time();
  read_time_manipulation_ = tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET;
  return Status::OK();
}

Status PgTxnManager::RestartReadPoint(SetupPerformOptionsAccessorTag tag) {
  CapRetryReadLimits(VERIFY_RESULT(
      RestartTransactionForRetry(tag, RetryRequestPB::FETCH_GLOBAL_LOCAL_LIMITS_ONLY)));
  return Status::OK();
}

Status PgTxnManager::CommitPlainTransaction(const std::optional<PgDdlCommitInfo>& ddl_commit_info) {
  return FinishPlainTransaction(Commit::kTrue, ddl_commit_info);
}

Status PgTxnManager::AbortPlainTransaction() {
  return FinishPlainTransaction(Commit::kFalse, std::nullopt /* ddl_commit_info */);
}

DdlMode PgTxnManager::GetDdlModeFromDdlState(
    const std::optional<DdlState> ddl_state,
    const std::optional<PgDdlCommitInfo>& ddl_commit_info) {
  return DdlMode{
      .has_docdb_schema_changes = ddl_state->has_docdb_schema_changes,
      .silently_altered_db = ddl_commit_info && ddl_commit_info->is_silent_altering
                                 ? std::optional(ddl_commit_info->db_oid)
                                 : std::nullopt,
      .use_regular_transaction_block = ddl_state->use_regular_transaction_block,
  };
}

Status PgTxnManager::FinishPlainTransaction(
    Commit commit, const std::optional<PgDdlCommitInfo>& ddl_commit_info) {
  // A query can end the transaction its retried statement ran in (a procedure's COMMIT) and start
  // another, whose reads must get full uncertainty windows.
  ResetRetryReadLimitCaps();
  if (PREDICT_FALSE(IsDdlMode() && IsDdlModeWithSeparateTransaction())) {
    // GH #22353 - A DML txn must be aborted or committed only when there is no active DDL txn
    // (ie. after any active DDL txn has itself committed or aborted). Silently ignoring this
    // scenario may lead to errors in the future. Convert this to an SCHECK once the GH issue is
    // resolved.
    LOG(WARNING) << "Received DML txn commit with DDL txn state active";
  }

  ClearHeldObjectLocks();
  if (!IsTxnInProgress()) {
    VLOG_TXN_STATE(2) << "No transaction in progress, nothing to commit.";
    return Status::OK();
  }

  const auto is_read_only = GetIsolationLevel() == IsolationLevel::NON_TRANSACTIONAL;
  if (is_read_only &&
      (!UsingObjectLocksLocally() ||
       client_->TryReleaseAllObjectLocksInSharedMemory())) {
    VLOG_TXN_STATE(2) << "This was a read-only transaction, nothing to commit.";
    ResetSession();
    return Status::OK();
  }

  // Aborting a transaction is on a best-effort basis. In the event that the abort RPC to the
  // tserver fails, we simply reset the transaction state here and return any error back to the
  // caller. In the event that the tserver recovers, it will eventually expire the transaction due
  // to inactivity.
  VLOG_TXN_STATE(2)
      << (commit ? "Committing" : "Aborting")
      << (is_read_only ? " read only" : "") << " transaction.";
  std::optional<DdlMode> ddl_mode = std::nullopt;
  // GH #22353 - We are only expected to reach inside the **if** condition, if the DDL, DML
  // transaction unification is enabled and we have a DDL statement within the transaction block.
  // Therefore, ideally here we should have a RSTATUS_DCHECK on
  // IsDdlModeWithRegularTransactionBlock() inside, instead of checking it in the if condition. We
  // do that only due to the linked bug GH #22353 where we can enter this function while executing
  // the ANALYZE command with DDL state set despite of using separate DDL transactions.
  if (ddl_state_ && IsDdlModeWithRegularTransactionBlock()) {
    ddl_mode.emplace(GetDdlModeFromDdlState(ddl_state_, ddl_commit_info));
  }
  VLOG_TXN_STATE(2) << "Sending FinishTransaction request with commit: " << commit << ", ddl_mode: "
                    << (ddl_mode ? ddl_mode->ToString() : "NULL");
  Status status = client_->FinishTransaction(commit, ddl_mode);
  VLOG_TXN_STATE(2) << "Transaction " << (commit ? "commit" : "abort") << " status: " << status;
  ResetSession();
  return status;
}

// Resets what is still kept here when a transaction starts, ends or is recreated. Postgres does the
// same to YbcPgTxnState in yb_xact_state.c.
void PgTxnManager::ResetSession() {
  ClearHeldObjectLocks();
  StartReadTimeHistory();

  follower_read_staleness_ms_.reset();
  enable_tracing_ = false;
  crosstxn_snapshot_read_time_is_used_ = false;
  read_time_manipulation_ = tserver::ReadTimeManipulation::NONE;
  read_only_stmt_ = false;
  clamp_uncertainty_window_ = false;

  // GH #22353 - Ideally the reset of the ddl_state_ should happen without the if condition, but
  // due to the linked bug GH #22353, we are resetting the DDL state only if DDL, DML transaction
  // unification is enabled and we have a DDL statement within the transaction block.
  // With transactional DDL disabled, we can enter this function while executing the ANALYZE command
  // with DDL state set. We don't want to clear out the DDL state in that case.
  // TODO(#26298): Add unit test with RC isolation level once supported since it can retry DDLs.
  if (IsDdlModeWithRegularTransactionBlock()) {
    ddl_state_.reset();
  }
}

Status PgTxnManager::SetDdlStateInPlainTransaction() {
  RSTATUS_DCHECK(!IsDdlModeWithSeparateTransaction(), IllegalState,
                 "SetDdlStateInPlainTransaction called when already in separate DDL Txn mode");

  VLOG_TXN_STATE(2);
  ddl_state_.emplace();
  ddl_state_->use_regular_transaction_block = true;
  VLOG_TXN_STATE(2);
  return Status::OK();
}

Status PgTxnManager::EnterSeparateDdlTxnMode() {
  RSTATUS_DCHECK(!IsDdlMode(), IllegalState,
                 "EnterSeparateDdlTxnMode called when already in DDL mode");
  VLOG_TXN_STATE(2);
  ddl_state_.emplace();
  ddl_state_->use_regular_transaction_block = false;
  VLOG_TXN_STATE(2);
  return Status::OK();
}

Status PgTxnManager::ExitSeparateDdlTxnModeWithAbort() {
  return ExitSeparateDdlTxnMode({});
}

Status PgTxnManager::ExitSeparateDdlTxnModeWithCommit(uint32_t db_oid, bool is_silent_altering) {
  return ExitSeparateDdlTxnMode(
    PgDdlCommitInfo{.db_oid = db_oid, .is_silent_altering = is_silent_altering});
}

Status PgTxnManager::ExitSeparateDdlTxnMode(const std::optional<PgDdlCommitInfo>& commit_info) {
  VLOG_TXN_STATE(2);
  const auto ddl_txn_block_enabled = YBCIsDdlTransactionBlockEnabled();
  if (!((ddl_txn_block_enabled && IsDdlModeWithSeparateTransaction()) ||
          (!ddl_txn_block_enabled && IsDdlMode()))) {
    RSTATUS_DCHECK(
        !commit_info, IllegalState,
        "Commit separate ddl txn called when not in a separate DDL transaction");
    return Status::OK();
  }

  const auto commit = commit_info ? Commit::kTrue : Commit::kFalse;
  const auto status = client_->FinishTransaction(
      commit,
      GetDdlModeFromDdlState(ddl_state_, commit_info));
  WARN_NOT_OK(status, Format("Failed to $0 DDL transaction", commit ? "commit" : "abort"));
  if (PREDICT_TRUE(status.ok() || !commit)) {
    // In case of an abort, reset the DDL mode here as we may later re-enter this function and retry
    // the abort as part of transaction error recovery if the status is not ok.
    ddl_state_.reset();
  }

  return status;
}

void PgTxnManager::DdlEnableForceCatalogModification() {
  if (PREDICT_FALSE(!ddl_state_)) {
    LOG(DFATAL) << "Unexpected call of " << __PRETTY_FUNCTION__ << " outside DDL";
    return;
  }

  ddl_state_->force_catalog_modification = true;
}

void PgTxnManager::SetDdlHasSyscatalogChanges() {
  if (PREDICT_FALSE(!ddl_state_)) {
    // There are only 2 cases where we may be performing DocDB schema changes outside of DDL mode:
    // 1. During initdb, when we do not use a transaction at all.
    // 2. When yb_non_ddl_txn_for_sys_tables_allowed is set. We would use a regular transaction.
    // has_docdb_schema_changes is mainly used for DDL atomicity, which is disabled for the PG
    // system catalog tables. Both cases above are primarily used for modifying the system catalog,
    // so there is no need to set this flag here.
    LOG_IF(
        DFATAL,
        !(YBCIsInitDbModeEnvVarSet() ||
          (IsTxnInProgress() && yb_non_ddl_txn_for_sys_tables_allowed)))
        << "Unexpected call of " << __PRETTY_FUNCTION__ << " outside DDL";
    return;
  }

  ddl_state_->has_docdb_schema_changes = true;
}

std::string PgTxnManager::TxnStateDebugStr() const {
  const auto& state = txn_state();
  return Format(
      "{ ddl_state: $0 read_only: $1 deferrable: $2 txn_in_progress: $3 txn_serial_no: $4 "
      "read_time_serial_no: $5 pg_isolation_level: $6 isolation_level: $7 }",
      ddl_state_, state.read_only, state.deferrable, state.in_progress, state.txn_serial_no,
      serial_no_, GetPgIsolationLevel(), GetIsolationLevel());
}

bool PgTxnManager::ShouldResetReadTime(std::optional<ReadTimeAction> read_time_action) const {
  return read_time_action && *read_time_action == ReadTimeAction::RESET;
}

bool PgTxnManager::ShouldClamp() const {
  return yb_read_after_commit_visibility == YB_RELAXED_READ_AFTER_COMMIT_VISIBILITY ||
         clamp_uncertainty_window_;
}

Status PgTxnManager::CheckConflictsAcrossReadTimeOptions(
    const tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options,
    std::optional<ReadTimeAction> read_time_action,
    tserver::ReadTimeManipulation manipulation,
    NonTransactionalWrites ops_has_non_transactional_writes) const {
  const auto has_read_time = read_time_options.has_read_time();

  if (read_restart_retry_in_progress_) {
    RSTATUS_DCHECK(
        !IsSerializableIsolation(), IllegalState,
        "Serializable transactions do not face read restart errors.");
    RSTATUS_DCHECK(
        !ShouldDeferReadPoint(), IllegalState, "Deferred reads do not face read restart errors.");
    RSTATUS_DCHECK(
        !UsesFollowerReads(), IllegalState, "Follower reads do not face read restart errors.");
  }

  if (ShouldResetReadTime(read_time_action) || ops_has_non_transactional_writes) {
    RSTATUS_DCHECK(
        manipulation != tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET, IllegalState,
        "Reset picks the read time in the storage layer, incompatible with "
        "ENSURE_READ_TIME_IS_SET which picks read time in the query layer");
    RSTATUS_DCHECK(
        !has_read_time, IllegalState,
        "Non transactional writes must pick a read time in the storage layer.");
    RSTATUS_DCHECK(
        !UsesFollowerReads(), IllegalState,
        "Follower reads are read only and do not occur with non transactional writes.");
  }

  if (IsSerializableIsolation()) {
    RSTATUS_DCHECK(
        !ShouldResetReadTime(read_time_action), IllegalState,
        "Reset read time occurs under non-transactional isolation, not serializable.");
    RSTATUS_DCHECK(
        !has_read_time, IllegalState,
        "Serializable transaction picks the read time in the storage layer and"
        " hence cannot use a passed read time.");
    RSTATUS_DCHECK(
        manipulation != tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET, IllegalState,
        "Serializable transaction picks the read time in the storage layer and"
        " ENSURE_READ_TIME picks read time in the query layer.");
    RSTATUS_DCHECK(
        !UsesFollowerReads(), IllegalState,
        "Follower reads are read only transactions and serializable is not applicable.");
  }
  return Status::OK();
}

void PgTxnManager::ClampCatalogReadTime(
    tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options) const {
  // Clamp the uncertainty window for catalog reads.
  //
  // User table reads need an uncertainty window to guarantee read-after-commit-visibility because
  // clock skew can cause a write's commit timestamp to exceed the reader's chosen read time.
  //
  // Catalog reads do not need this. Catalog operations use object locks (shared for reads,
  // exclusive for writes) instead of relying solely on MVCC. A concurrent DDL writer must hold
  // an exclusive lock, and the catalog reader can only acquire its shared lock after that
  // exclusive lock is released. The lock release happens strictly after the DDL transaction
  // commits, so it propagates the commit hybrid time. By the time the reader picks its catalog
  // snapshot read time, that time is guaranteed to be >= the commit time of any concurrent DDL.
  //
  // The guarantee is also maintained when postgres uses AcceptInvalidationMessages instead of
  // share locks: the exclusive lock release still propagates the commit time before invalidation
  // messages are applied and a new catalog read time is chosen. The object lock release
  // happens before postgres acknowledges the catalog write, maintaining the same guarantee.
  //
  // Without clamping, the uncertainty window causes spurious read restart errors on catalog
  // tables that are unnecessary given the object-lock / invalidation-messages protocol.
  read_time_options.set_clamp_uncertainty_window(true);
}

Status PgTxnManager::SetupReadTimeOptions(
    tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options,
    std::optional<ReadTimeAction> read_time_action,
    NonTransactionalWrites ops_has_non_transactional_writes,
    SkipReadTimeOptions skip_read_time_options,
    IsCatalogSnapshot is_catalog_snapshot) {
  read_time_options.set_read_time_serial_no_history_min(serial_no_.min_read_time());

  if (skip_read_time_options) {
    // Not all RPCs target docdb data and hence do not need a read time.
    // In fact, this might be too early to determine read time options.
    // However, the RPC still needs to restart the transaction if necessary.
    // Invalid read_time_serial_no skips read time logic on the proxy.
    return Status::OK();
  }

  read_time_options.set_read_time_serial_no(serial_no_.read_time());
  if (retry_global_limit_cap_) {
    read_time_options.set_global_limit_cap_ht(retry_global_limit_cap_.ToUint64());
    *read_time_options.mutable_local_limit_caps() = retry_local_limit_caps_;
  }

  // read_time may be set by
  // - PgSession::SetReadTimeIfPresent.
  // - cross txn snapshot mechanism below.
  // cross txn snapshot does not apply to catalog snapshot.
  if (crosstxn_snapshot_read_time_is_used_ && !is_catalog_snapshot) {
    RETURN_NOT_OK(CheckConflictWithCrossTxnSnapshotTime(
        read_time_action, ops_has_non_transactional_writes, read_time_options.has_read_time()));
  }

  const auto manipulation =
      GetActualReadTimeManipulator(GetIsolationLevel(), read_time_manipulation_, read_time_action);
  if (!IsDdlModeWithSeparateTransaction() && !is_catalog_snapshot) {
    // The state in read_time_manipulation_ is only for kPlain transactions. And if YSQL switches to
    // kDdl mode for sometime, we should keep read_time_manipulation_ as is so that once YSQL
    // switches back to kPlain mode, the read_time_manipulation_ is not lost.
    //
    // read_time_manipulation_ is not intended for catalog ops but for user table ops.
    read_time_manipulation_ = tserver::ReadTimeManipulation::NONE;
  }

  const auto need_defer_read_point = ShouldDeferReadPoint();

  RETURN_NOT_OK(CheckConflictsAcrossReadTimeOptions(
      read_time_options, read_time_action, manipulation, ops_has_non_transactional_writes));

  if (ShouldResetReadTime(read_time_action)) {
    read_time_options.mutable_read_time()->Clear();
    return Status::OK();
  }

  if (ops_has_non_transactional_writes || read_time_options.has_read_time()) {
    return Status::OK(); // Other read time options below do not apply.
  }

  // Catalog reads of a SERIALIZABLE transaction take a read time too, and the tserver serves them
  // as snapshot reads: this is to avoid taking read intents and conflict resolution for catalog
  // reads.
  if (is_catalog_snapshot) {
    ClampCatalogReadTime(read_time_options);
    return Status::OK();
  }

  if (IsSerializableIsolation()) {
    return Status::OK();
  }

  if (crosstxn_snapshot_read_time_is_used_) {
    if (auto it = crosstxn_explicit_snapshot_read_time_.find(serial_no_.read_time());
        it != crosstxn_explicit_snapshot_read_time_.end()) {
      // i.e., the "USE SNAPSHOT" option is set with the CREATE REPLICATION SLOT command
      ReadHybridTime::FromUint64(it->second).ToPB(read_time_options.mutable_read_time());
      return Status::OK();
    }
  }

  if (UsesFollowerReads()) {
    read_time_options.mutable_follower_read_staleness_ms()->set_value(
        static_cast<uint32_t>(*follower_read_staleness_ms_));
    return Status::OK();
  }

  if (ShouldClamp()) {
    read_time_options.set_clamp_uncertainty_window(true);
    return Status::OK();
  }

  // Fast-path txns and serializable isolation transactions do not need deferred mode since they
  // can't face read restart errors. We return early if ops_has_non_transactional_writes/
  // IsSerializableIsolation().
  if (need_defer_read_point) {
    read_time_options.set_defer_read_point(true);
    return Status::OK();
  }

  // In parallel execution (leader and workers), always pick read time on the proxy instead
  // of a remote tserver. This is required because the "used_read_time" mechanism
  // doesn't work with parallel rpcs. In other words, if some operation from Pg to the proxy
  // doesn't have a read time picked already and expects one to be picked on the remote tserver,
  // no simultaneous operation should be performed before the response for the rpc is received.
  //
  // For serializable isolation, there is no read time.
  if (!IsDdlModeWithSeparateTransaction() &&
      (manipulation == tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET ||
       (pg_callbacks_.IsInParallelMode() &&
        !yb_skip_ensure_read_time_in_parallel_execution && !UsesFollowerReads()))) {
    read_time_options.set_read_time_manipulation(
        tserver::ReadTimeManipulation::ENSURE_READ_TIME_IS_SET);
  }

  return Status::OK();
}

// How the current read point gets its read time. The session ignores the answer once the read point
// has one, except for the two sources that apply to each request.
Result<tserver::ReadTimeSource> PgTxnManager::GetReadTimeSource(
    std::optional<ReadTimeAction> read_time_action,
    NonTransactionalWrites ops_has_non_transactional_writes, bool has_fixed_read_time,
    IsCatalogSnapshot is_catalog_snapshot) const {
  if (crosstxn_snapshot_read_time_is_used_ && !is_catalog_snapshot) {
    RETURN_NOT_OK(CheckConflictWithCrossTxnSnapshotTime(
        read_time_action, ops_has_non_transactional_writes, has_fixed_read_time));
  }
  if (ShouldResetReadTime(read_time_action)) {
    return tserver::PICKED_AGAIN_BY_TABLET;
  }
  if (has_fixed_read_time) {
    return tserver::FIXED_BY_POSTGRES;
  }
  if (ops_has_non_transactional_writes) {
    return tserver::PICKED_BY_TABLET;
  }
  if (is_catalog_snapshot) {
    // See ClampCatalogReadTime.
    return tserver::PICKED_NOW_EXACT;
  }
  if (IsSerializableIsolation()) {
    return tserver::PICKED_BY_TABLET;
  }
  if (UsesFollowerReads()) {
    return tserver::PICKED_FOR_FOLLOWERS;
  }
  if (ShouldClamp()) {
    return tserver::PICKED_NOW_EXACT;
  }
  if (ShouldDeferReadPoint()) {
    return tserver::PICKED_NOW_DEFERRED;
  }
  // Requests that are sent without waiting for each other must not depend on a read time that
  // comes back with a response.
  const auto sent_concurrently =
      (read_time_action && *read_time_action == ReadTimeAction::ENSURE_IS_SET) ||
      read_point_picked_now_ == serial_no_.read_time() ||
      (pg_callbacks_.IsInParallelMode() && !yb_skip_ensure_read_time_in_parallel_execution);
  return sent_concurrently ? tserver::PICKED_NOW : tserver::PICKED_BY_TABLET;
}

Status PgTxnManager::AddSessionCommands(
    tserver::PgPerformOptionsPB& options, NonTransactionalWrites ops_has_non_transactional_writes,
    std::optional<ReadTimeAction> read_time_action, SkipReadTimeOptions skip_read_time_options,
    IsCatalogSnapshot is_catalog_snapshot) const {
  auto& begin = *options.add_commands()->mutable_begin_transaction();
  begin.set_number(txn_state().txn_serial_no);
  begin.set_oldest_read_point(serial_no_.min_read_time());

  if (GetIsolationLevel() != IsolationLevel::NON_TRANSACTIONAL) {
    auto& start = *options.add_commands()->mutable_start_distributed_transaction();
    start.set_isolation(GetIsolationLevel());
    start.set_priority(txn_state().priority);
  }

  if (!skip_read_time_options) {
    ReadHybridTime fixed_read_time;
    if (options.read_time_options().has_read_time()) {
      fixed_read_time = ReadHybridTime::FromPB(options.read_time_options().read_time());
    }
    if (crosstxn_snapshot_read_time_is_used_ && !is_catalog_snapshot && !fixed_read_time) {
      // The "USE SNAPSHOT" option of the CREATE REPLICATION SLOT command.
      if (const auto it = crosstxn_explicit_snapshot_read_time_.find(serial_no_.read_time());
          it != crosstxn_explicit_snapshot_read_time_.end()) {
        fixed_read_time = ReadHybridTime::FromUint64(it->second);
      }
    }
    auto& use = *options.add_commands()->mutable_use_read_point();
    use.set_number(serial_no_.read_time());
    use.set_read_time_source(VERIFY_RESULT(GetReadTimeSource(
        read_time_action, ops_has_non_transactional_writes, static_cast<bool>(fixed_read_time),
        is_catalog_snapshot)));
    if (use.read_time_source() == tserver::FIXED_BY_POSTGRES) {
      fixed_read_time.ToPB(use.mutable_fixed_read_time());
    } else if (use.read_time_source() == tserver::PICKED_FOR_FOLLOWERS) {
      use.set_follower_staleness_ms(static_cast<uint32_t>(*follower_read_staleness_ms_));
    }
    if (retry_global_limit_cap_ && !IsSerializableIsolation() &&
        use.read_time_source() != tserver::PICKED_AGAIN_BY_TABLET) {
      use.set_global_limit_cap_ht(retry_global_limit_cap_.ToUint64());
      *use.mutable_local_limit_caps() = retry_local_limit_caps_;
    }
  }
  return Status::OK();
}

Status PgTxnManager::SetupPerformOptions(
    SetupPerformOptionsAccessorTag, tserver::PgPerformOptionsPB& options,
    NonTransactionalWrites ops_has_non_transactional_writes,
    std::optional<ReadTimeAction> read_time_action,
    SkipReadTimeOptions skip_read_time_options, IsCatalogSnapshot is_catalog_snapshot) {
  if (!IsDdlModeWithSeparateTransaction() && !IsTxnInProgress()) {
    pg_callbacks_.NextTxnSerialNo();
    StartReadTimeHistory();
  }
  const auto& state = txn_state();
  options.set_isolation(GetIsolationLevel());
  options.set_ddl_mode(IsDdlMode());
  options.set_ddl_use_regular_transaction_block(IsDdlModeWithRegularTransactionBlock());
  options.set_yb_non_ddl_txn_for_sys_tables_allowed(yb_non_ddl_txn_for_sys_tables_allowed);
  options.set_trace_requested(enable_tracing_);
  options.set_txn_serial_no(state.txn_serial_no);
  options.set_active_sub_transaction_id(state.active_sub_transaction_id);
  options.set_xcluster_target_ddl_bypass(yb_xcluster_target_ddl_bypass);
  options.set_pg_txn_start_us(pg_txn_start_us_);
  options.set_connected_database_oid(connected_database_oid_);
  options.set_origination_ht(GetOriginationHt());
  options.set_using_table_locks_globally(UsingObjectLocksGloballyForCurrentTxn());
  options.set_using_table_locks_locally(UsingObjectLocksLocally());
  options.set_uses_catalog_snapshot(is_catalog_snapshot);
  // Follower reads are applicable on user tables and as such catalog ops bypass it.
  options.set_read_from_followers(UsesFollowerReads() && !is_catalog_snapshot);

  if (state.use_saved_priority) {
    options.set_use_existing_priority(true);
  } else if (state.has_priority) {
    options.set_priority(state.priority);
  }

  if (yb_explicit_session_commands && !IsDdlModeWithSeparateTransaction()) {
    RETURN_NOT_OK(AddSessionCommands(
        options, ops_has_non_transactional_writes, read_time_action, skip_read_time_options,
        is_catalog_snapshot));
  } else {
    RETURN_NOT_OK(SetupReadTimeOptions(
        *options.mutable_read_time_options(), read_time_action, ops_has_non_transactional_writes,
        skip_read_time_options, is_catalog_snapshot));
  }

  options.set_force_global_transaction(yb_force_global_transaction);
  options.set_force_tablespace_locality(yb_force_tablespace_locality);
  options.set_force_tablespace_locality_oid(yb_force_tablespace_locality_oid);
  return Status::OK();
}

double PgTxnManager::GetTransactionPriority() const {
  const auto& state = txn_state();
  if (!state.has_priority) {
    return 0.0;
  }

  if (state.priority <= yb::kRegularTxnUpperBound) {
    return ToTxnPriority(state.priority,
                         yb::kRegularTxnLowerBound,
                         yb::kRegularTxnUpperBound);
  }

  return ToTxnPriority(state.priority,
                       yb::kHighPriTxnLowerBound,
                       yb::kHighPriTxnUpperBound);
}

YbcTxnPriorityRequirement PgTxnManager::GetTransactionPriorityType() const {
  const auto& state = txn_state();
  if (!state.has_priority || (state.priority <= yb::kRegularTxnUpperBound)) {
    return kLowerPriorityRange;
  }
  if (state.priority < yb::kHighPriTxnUpperBound) {
    return kHigherPriorityRange;
  }
  return kHighestPriority;
}

void PgTxnManager::StartReadTimeHistory() {
  serial_no_.StartTxn(
      is_read_time_history_cutoff_disabled_,
      pg_callbacks_.GetCatalogSnapshotReadPoint(
          0 /* table_oid*/, false /* create_if_not_exists */));
  crosstxn_explicit_snapshot_read_time_.clear();
}

void PgTxnManager::DumpSessionState(YbcPgSessionState* session_data) {
  VLOG(2) << "DumpSessionState: read_time_serial_no=" << serial_no_.read_time();
  session_data->read_time_serial_no = serial_no_.read_time();
  // TODO (#30932): Dump and Restore other necessary session state here.
}

void PgTxnManager::RestoreSessionState(const YbcPgSessionState& session_data) {
  VLOG(2) << "RestoreSessionState: read_time_serial_no=" << session_data.read_time_serial_no;
  serial_no_.Set(session_data.read_time_serial_no);
  VLOG_TXN_STATE(2);
}

YbcReadPointHandle PgTxnManager::GetCurrentReadPoint() const {
  return serial_no_.read_time();
}

YbcReadPointHandle PgTxnManager::GetMaxReadPoint() const { return serial_no_.max_read_time(); }

TxnReadPoint PgTxnManager::GetCurrentReadPointState() const {
  return TxnReadPoint{txn_state().txn_serial_no, serial_no_.read_time()};
}

// Requires that any pending buffered entities are flushed at
// the current read point before restoring to read_point.
Status PgTxnManager::RestoreReadPoint(YbcReadPointHandle read_point) {
  if (VLOG_IS_ON(2) || yb_debug_log_snapshot_mgmt) {
    LOG(INFO) << "Setting read time serial_no to : " << read_point
              << ", current read time serial number: " << serial_no_.read_time()
              << " for txn serial number: " << txn_state().txn_serial_no;
  }
  return serial_no_.RestoreReadTime(read_point);
}

Status PgTxnManager::RestoreReadPoint(const TxnReadPoint& saved_read_point) {
  // Only restore if the current txn matches the saved
  if (txn_state().txn_serial_no != saved_read_point.txn) {
    if (VLOG_IS_ON(2) || yb_debug_log_snapshot_mgmt) {
      LOG(INFO) << "Skipping RestoreReadPoint: saved txn " << saved_read_point.txn
                << " but current is " << txn_state().txn_serial_no;
    }
    return Status::OK();
  }
  return RestoreReadPoint(saved_read_point.read_time_serial_no);
}

Result<YbcReadPointHandle> PgTxnManager::RegisterSnapshotReadTime(
    uint64_t read_time, bool use_read_time) {
  RETURN_NOT_OK(CheckConflictWithCrossTxnSnapshotTime());
  const auto read_time_serial_no = serial_no_.read_time();
  auto [it, inserted] =
      crosstxn_explicit_snapshot_read_time_.emplace(read_time_serial_no, read_time);
  RSTATUS_DCHECK(
      inserted, IllegalState, "Current read point already has assigned snapshot read time");
  if (use_read_time) {
    crosstxn_snapshot_read_time_is_used_ = true;
  }
  return it->first;
}

Result<std::string> PgTxnManager::ExportSnapshot(
    SetupPerformOptionsAccessorTag tag, const YbcPgTxnSnapshot& snapshot,
    std::optional<YbcReadPointHandle> explicit_read_time) {
  RETURN_NOT_OK(CheckConflictWithCrossTxnSnapshotTime());
  tserver::PgExportTxnSnapshotRequestPB req;
  auto& snapshot_pb = *req.mutable_snapshot();
  snapshot_pb.set_db_oid(snapshot.db_id);
  snapshot_pb.set_isolation_level(snapshot.iso_level);
  snapshot_pb.set_read_only(snapshot.read_only);
  std::optional<uint64_t> crosstxn_explicit_read_time_value;
  std::optional read_time_action{ReadTimeAction::ENSURE_IS_SET};
  if (explicit_read_time.has_value()) {
    const auto i = crosstxn_explicit_snapshot_read_time_.find(*explicit_read_time);
    RSTATUS_DCHECK(
        i != crosstxn_explicit_snapshot_read_time_.end(), IllegalState, "Bad read time handle");
    crosstxn_explicit_read_time_value = i->second;
    read_time_action.reset();
  }
  auto& options = *req.mutable_options();
  const auto set_explicit_read_time = [&options, &crosstxn_explicit_read_time_value] {
    if (crosstxn_explicit_read_time_value) {
      ReadHybridTime::FromUint64(*crosstxn_explicit_read_time_value).ToPB(
          options.mutable_read_time_options()->mutable_read_time());
    }
  };
  if (yb_explicit_session_commands) {
    set_explicit_read_time();
  }
  RETURN_NOT_OK(
      SetupPerformOptions(tag, options, NonTransactionalWrites::kFalse, read_time_action));
  set_explicit_read_time();
  auto res = client_->ExportTxnSnapshot(&req);
  if (res.ok()) {
    has_exported_snapshots_ = true;
  }
  return res;
}

Result<YbcPgTxnSnapshot> PgTxnManager::ImportSnapshot(
    SetupPerformOptionsAccessorTag tag, std::string_view snapshot_id) {
  RETURN_NOT_OK(CheckConflictWithCrossTxnSnapshotTime());
  tserver::PgPerformOptionsPB options;
  RETURN_NOT_OK(SetupPerformOptions(tag, options, NonTransactionalWrites::kFalse));
  const auto snapshot = VERIFY_RESULT(client_->ImportTxnSnapshot(snapshot_id, std::move(options)));
  crosstxn_snapshot_read_time_is_used_ = true;

  return YbcPgTxnSnapshot{
      .db_id = snapshot.db_oid(),
      .iso_level = implicit_cast<int>(snapshot.isolation_level()),
      .read_only = snapshot.read_only()};
}

Status PgTxnManager::CheckConflictWithCrossTxnSnapshotTime(
    std::optional<ReadTimeAction> read_time_action,
    NonTransactionalWrites ops_has_non_transactional_writes, bool has_read_time) const {
  SCHECK(
      !UsesFollowerReads(), NotSupported,
      "Cannot set both 'transaction snapshot' and 'yb_read_from_followers' in the same "
      "transaction.");
  SCHECK_EQ(
      yb_read_time, 0, NotSupported,
      "Cannot set both 'transaction snapshot' and 'yb_read_time' in the same transaction.");
  SCHECK_EQ(
      yb_read_after_commit_visibility, YB_STRICT_READ_AFTER_COMMIT_VISIBILITY, NotSupported,
      "Cannot set both 'transaction snapshot' and 'yb_read_after_commit_visibility' in the same "
      "transaction.");
  SCHECK(!IsDdlMode(), NotSupported, "Cannot run DDL with exported/imported snapshot.");
  SCHECK(
      !IsSerializableIsolation(), NotSupported,
      "Serializable transaction picks its own snapshot in the storage layer.");
  SCHECK(
      !txn_state().deferrable,
      NotSupported, "Deferred read point can't be used with exported/imported snapshot.");
  RSTATUS_DCHECK(
      !read_restart_retry_in_progress_, IllegalState,
      "Exported/imported snapshots must not be retried at a different read point.");
  SCHECK(
      !ShouldResetReadTime(read_time_action) && !ops_has_non_transactional_writes, NotSupported,
      "Cannot pick a read time in the storage layer with exported/imported snapshot.");
  SCHECK(
      !has_read_time, NotSupported, "Cannot use a snapshot if a read time is already passed");
  return Status::OK();
}

void PgTxnManager::ClearExportedTxnSnapshots() {
  if (!has_exported_snapshots_) {
    return;
  }
  has_exported_snapshots_ = false;
  const auto s = client_->ClearExportedTxnSnapshots();
  LOG_IF(DFATAL, !s.ok()) << "Faced error while deleting exported snapshots. Error Details: " << s;
}

Status PgTxnManager::RollbackToSubTransaction(
    SetupPerformOptionsAccessorTag tag, SubTransactionId id) {
  held_object_locks_->EraseStartingFromSubTransaction(id);
  if (!IsTxnInProgress()) {
    VLOG_TXN_STATE(2) << "No transaction in progress, nothing to rollback.";
    return Status::OK();
  }
  if (GetIsolationLevel() == IsolationLevel::NON_TRANSACTIONAL &&
      !UsingObjectLocksLocally()) {
    VLOG(4) << "This isn't a distributed transaction, so nothing to rollback.";
    return Status::OK();
  }
  tserver::PgPerformOptionsPB options;
  RETURN_NOT_OK(SetupPerformOptions(tag, options, NonTransactionalWrites::kFalse));
  return client_->RollbackToSubTransaction(id, &options);
}

bool PgTxnManager::TryAcquireObjectLock(
    const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type) {
  // It is safe to use fast path locking only for statements that would eventually be associated
  // with kPlain type at PgClientSession, since fast path locking always assigns locks under the
  // plain transaction.
  if (IsDdlMode() && !IsDdlModeWithRegularTransactionBlock()) {
    return false;
  }

  if (IsObjectLockHeld(lock_id, lock_type)) {
    DEBUG_ONLY(DEBUG_UpdateLastObjectLockingInfo());
    return true;
  }

  if (!client_->TryAcquireObjectLockInSharedMemory(
        txn_state().active_sub_transaction_id, lock_id, lock_type)) {
    return false;
  }
  RecordObjectLockHeld(lock_id, lock_type);
  DEBUG_ONLY(DEBUG_UpdateLastObjectLockingInfo());
  return true;
}

Status PgTxnManager::AcquireObjectLock(
    SetupPerformOptionsAccessorTag tag,
    const YbcObjectLockId& lock_id, YbcObjectLockMode mode,
    bool is_session_lock,
    std::optional<PgTablespaceOid> tablespace_oid) {
  RETURN_NOT_OK(CalculateIsolation(
      false /* read_only, doesn't matter */,
      GetTxnPriorityRequirement(RowMarkType::ROW_MARK_ABSENT),
      IsLocalObjectLockOp(mode <= YbcObjectLockMode::YB_OBJECT_ROW_EXCLUSIVE_LOCK)));
  tserver::PgPerformOptionsPB options;
  RETURN_NOT_OK(SetupPerformOptions(
      tag, options, NonTransactionalWrites::kFalse, /* read_time_action= */ {},
      SkipReadTimeOptions::kTrue));
  RETURN_NOT_OK(client_->AcquireObjectLock(
      &options, lock_id, mode, is_session_lock, tablespace_oid));
  // Session locks are released individually, and locks of a separate DDL transaction are released
  // when that transaction ends, so only track transaction locks of the regular transaction.
  if (!is_session_lock && !(IsDdlMode() && !IsDdlModeWithRegularTransactionBlock())) {
    if (auto lock_type = docdb::MakeObjectLockFastpathLockType(TableLockType(mode))) {
      RecordObjectLockHeld(lock_id, *lock_type);
    }
  }
  DEBUG_ONLY(DEBUG_UpdateLastObjectLockingInfo());
  return Status::OK();
}

bool PgTxnManager::IsObjectLockHeld(
    const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type) {
  if (held_object_locks_->empty()) {
    return false;
  }
  // If the transaction was aborted on the DocDB side, the shared state is disabled and the locks
  // recorded so far are no longer held.
  if (!client_->IsObjectLockSharedStateEnabled()) {
    VLOG_WITH_FUNC(2) << "Object lock shared state disabled, dropping "
                      << held_object_locks_->size() << " held locks";
    ClearHeldObjectLocks();
    return false;
  }
  return held_object_locks_->Contains(lock_id, lock_type);
}

void PgTxnManager::RecordObjectLockHeld(
    const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type) {
  if (!client_->IsObjectLockSharedStateEnabled()) {
    return;
  }
  held_object_locks_->Add({
      .subtxn_id = txn_state().active_sub_transaction_id,
      .database_oid = lock_id.db_oid,
      .relation_oid = lock_id.relation_oid,
      .object_oid = lock_id.object_oid,
      .object_sub_oid = lock_id.object_sub_oid,
      .lock_type = lock_type});
}

void PgTxnManager::ClearHeldObjectLocks() {
  VLOG_IF_WITH_FUNC(2, !held_object_locks_->empty())
      << "Clearing " << held_object_locks_->size() << " held object locks";
  held_object_locks_->Clear();
}

void PgTxnManager::SetTransactionHasWrites() {
  YbcPgTxnOpNeeds needs = {};
  needs.is_write = true;
  pg_callbacks_.RecordTxnOperation(&needs);
}

Result<bool> PgTxnManager::TransactionHasNonTransactionalWrites() const {
  RSTATUS_DCHECK(
      IsTxnInProgress(), IllegalState,
      "Transaction is not in progress, cannot check fast-path writes");
  return txn_state().has_writes && GetIsolationLevel() == NON_TRANSACTIONAL;
}

YbcTxnPriorityRequirement PgTxnManager::GetTxnPriorityRequirement(RowMarkType row_mark_type) const {
  if (IsDdlMode()) {
    // DDLs acquire object locks to serialize conflicting concurrent DDLs. Concurrent DDLs that
    // don't conflict can make progress without blocking each other.
    //
    // However, if object locks are disabled, concurrent DDLs are disallowed for safety.
    // This is done by relying on conflicting increments to the catalog version (most DDLs do this
    // except some like CREATE TABLE). Note that global DDLs (those that affect catalog tables
    // shared across databases) conflict with all other DDLs since they increment all per-db
    // catalog versions.
    //
    // We want ANALYZE DDLs spawned by auto-analyze to be pre-empted in case of such concurrent
    // DDL conflicts. To achieve this, all regular DDLs take a FOR KEY SHARE lock on the catalog
    // version row with the highest priority and ANALYZE spawned by auto-analyze takes a
    // FOR UPDATE exclusive lock with the lowest priority. Given DDLs run with fail-on-conflict
    // concurrency control, these priorities achieve the goal.
    //
    // The lowest priority is used for auto-analyze instead of the higher priority range because a
    // DDL that joins an already started plain transaction block keeps the regular range priority
    // picked by the first, non-DDL statement of that block, and would otherwise lose to
    // auto-analyze.
    //
    // Regular DDLs keep the highest priority: since conflict resolution aborts the incoming
    // transaction on a priority tie, a single priority shared by all DDLs makes concurrent DDL
    // conflicts resolve in favour of the first writer, and keeps a plain user transaction from
    // aborting a DDL.
    //
    // With object level locking, priorities are meaningless since DDLs don't rely on DocDB's
    // conflict resolution for concurrent DDLs.
    return yb_use_internal_auto_analyze_service_conn ? kLowestPriority : kHighestPriority;
  }
  if (GetPgIsolationLevel() == PgIsolationLevel::READ_COMMITTED) {
    return kHighestPriority;
  }
  return RowMarkNeedsHigherPriority(row_mark_type) ? kHigherPriorityRange : kLowerPriorityRange;
}

}  // namespace yb::pggate
