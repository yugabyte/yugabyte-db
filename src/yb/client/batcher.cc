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

#include "yb/client/batcher.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/range/adaptors.hpp>

#include "yb/ash/wait_state.h"

#include "yb/client/async_rpc.h"
#include "yb/client/client-internal.h"
#include "yb/client/client.h"
#include "yb/client/client_error.h"
#include "yb/client/error.h"
#include "yb/client/error_collector.h"
#include "yb/client/in_flight_op.h"
#include "yb/client/meta_cache.h"
#include "yb/client/rejection_score_source.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/transaction.h"
#include "yb/client/yb_op.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/pgsql_utils.h"
#include "yb/common/transaction_error.h"
#include "yb/common/wire_protocol.h"

#include "yb/gutil/stl_util.h"
#include "yb/gutil/strings/join.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/local_call.h"

#include "yb/tserver/tserver.messages.h"

#include "yb/util/debug-util.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"

// When this flag is set to false and we have separate errors for operation, then batcher would
// report IO Error status. Otherwise we will try to combine errors from separate operation to
// status of batch. Useful in tests, when we don't need complex error analysis.
DEFINE_test_flag(int32, slowdown_batcher_callback_ms, 0,
    "Slow down Batcher::Run() by this many milliseconds. Used to observe the "
    "server_clientcb thread in its per-DB cgroup during integration tests.");

DEFINE_test_flag(bool, combine_batcher_errors, false,
                 "Whether combine errors into batcher status.");
DEFINE_test_flag(double, simulate_tablet_lookup_does_not_match_partition_key_probability, 0.0,
                 "Probability for simulating the error that happens when a key is not in the key "
                 "range of the resolved tablet's partition.");
DEFINE_test_flag(bool, fail_batcher_rpc, false, "Fail batcher RPCs for testing purposes.");

DEFINE_RUNTIME_AUTO_bool(enable_write_pipelining_infra, kLocalVolatile, false, true,
    "Enable the infrastructure required for write pipelining. Pipelined writes are sent with "
    "use_async_write set and awaited with the WaitForAsyncWrite RPC. Picked once per "
    "transaction, so a change does not affect transactions already in progress.");

DEFINE_RUNTIME_bool(ysql_enable_write_pipelining, true,
    "Enable pipelining of write statements within a transaction. When enabled, multiple read and "
    "write statements in a transaction are executed concurrently, reducing overall latency. "
    "Picked once per transaction, so a change does not affect transactions already in "
    "progress.");

using std::pair;
using std::shared_ptr;

using namespace std::placeholders;

namespace yb {

namespace client {

namespace internal {

// TODO: instead of using a string error message, make Batcher return a status other than IOError.
// (https://github.com/YugaByte/yugabyte-db/issues/702)
const std::string Batcher::kErrorReachingOutToTServersMsg(
    "Errors occurred while reaching out to the tablet servers");

namespace {

const auto kGeneralErrorStatus = STATUS(IOError, Batcher::kErrorReachingOutToTServersMsg);

bool UseAsyncWrites(YBTableType table_type, const YBTransaction* transaction) {
  // Use async writes for transactional writes in YSQL.
  return table_type == YBTableType::PGSQL_TABLE_TYPE && transaction &&
         transaction->UseAsyncWrites();
}

bool OpSkipIntents(const YBOperation& op) {
  switch (op.type()) {
    case YBOperation::Type::PGSQL_READ:
      return HasSkipIntents(down_cast<const YBPgsqlReadOp&>(op).request());
    case YBOperation::Type::PGSQL_WRITE:
      return HasSkipIntents(down_cast<const YBPgsqlWriteOp&>(op).request());
    case YBOperation::Type::QL_READ:     [[fallthrough]];
    case YBOperation::Type::QL_WRITE:    [[fallthrough]];
    case YBOperation::Type::REDIS_READ:  [[fallthrough]];
    case YBOperation::Type::REDIS_WRITE: [[fallthrough]];
    case YBOperation::Type::PGSQL_LOCK:
      return false;
  }
  LOG(FATAL) << "Internal error: unknown operation: " << op.type();
  return false;
}

bool OpReadAtInTxnLimit(const YBOperation& op) {
  switch (op.type()) {
    case YBOperation::Type::PGSQL_READ:
      return ReadAtInTxnLimit(down_cast<const YBPgsqlReadOp&>(op).request());
    case YBOperation::Type::PGSQL_WRITE:
      return ReadAtInTxnLimit(down_cast<const YBPgsqlWriteOp&>(op).request());
    case YBOperation::Type::QL_READ:     [[fallthrough]];
    case YBOperation::Type::QL_WRITE:    [[fallthrough]];
    case YBOperation::Type::REDIS_READ:  [[fallthrough]];
    case YBOperation::Type::REDIS_WRITE: [[fallthrough]];
    case YBOperation::Type::PGSQL_LOCK:
      return false;
  }
  LOG(FATAL) << "Internal error: unknown operation: " << op.type();
  return false;
}

bool OpForceSnapshotRead(const YBOperation& op) {
  return op.type() == YBOperation::Type::PGSQL_READ &&
         down_cast<const YBPgsqlReadOp&>(op).force_snapshot_read();
}

// For per-RPC flags. Unlike skip_intents, which decides Batcher::transaction() and so must agree
// across every op in the batcher, these shape the request of one RPC, which all ops of a group
// share, so the ops must agree. Checked below rather than assumed.
Result<bool> GroupAgreesOn(
    const InFlightOpsGroup& group, bool (*pred)(const YBOperation&), const char* name) {
  const auto result = pred(*group.begin->yb_op);
  for (auto it = group.begin; it != group.end; ++it) {
    RSTATUS_DCHECK_EQ(
        pred(*it->yb_op), result, IllegalState,
        Format("Ops of one group disagree on $0: $1", name, group.ToString()));
  }
  return result;
}

}  // namespace

// About lock ordering in this file:
// ------------------------------
// The locks must be acquired in the following order:
//   - Batcher::lock_
//   - InFlightOp::lock_
//
// It's generally important to release all the locks before either calling
// a user callback, or chaining to another async function, since that function
// may also chain directly to the callback. Without releasing locks first,
// the lock ordering may be violated, or a lock may deadlock on itself (these
// locks are non-reentrant).
// ------------------------------------------------------------

Batcher::Batcher(
    YBClient* client,
    const YBSessionPtr& session,
    YBTransactionPtr transaction,
    ConsistentReadPoint* read_point,
    bool force_consistent_read,
    int64_t leader_term,
    ThreadSafeArenaPtr arena)
    : client_(client),
      weak_session_(session),
      async_rpc_metrics_(session->async_rpc_metrics()),
      transaction_(std::move(transaction)),
      read_point_(read_point),
      force_consistent_read_(force_consistent_read),
      leader_term_(leader_term),
      arena_(std::move(arena)) {}

Batcher::~Batcher() {
  LOG_IF_WITH_PREFIX(DFATAL, outstanding_rpcs_ != 0)
      << "Destroying batcher with running rpcs: " << outstanding_rpcs_;
  CHECK(
      state_ == BatcherState::kComplete || state_ == BatcherState::kAborted ||
      state_ == BatcherState::kGatheringOps)
      << "Bad state: " << state_;

  RequestsFinished();
}

void Batcher::Abort(const Status& status) {
  for (auto& op : ops_queue_) {
    error_collector_.AddError(op.yb_op, status);
  }
  combined_error_ = status;
  state_ = BatcherState::kAborted;
  FlushFinished();
}

void Batcher::SetDeadline(CoarseTimePoint deadline) {
  deadline_ = deadline;
}

void Batcher::SetPoolTag(rpc::ThreadPoolTag pool_tag) {
  pool_tag_ = pool_tag;
}

bool Batcher::HasPendingOperations() const {
  return !ops_.empty();
}

size_t Batcher::CountBufferedOperations() const {
  if (state_ == BatcherState::kGatheringOps) {
    return ops_.size();
  } else {
    // If we've already started to flush, then the ops aren't
    // considered "buffered".
    return 0;
  }
}

void Batcher::FlushFinished() {
  if (state_ != BatcherState::kAborted) {
    state_ = BatcherState::kComplete;
  }

  YBSessionPtr session = weak_session_.lock();
  if (session) {
    // Important to do this outside of the lock so that we don't have
    // a lock inversion deadlock -- the session lock should always
    // come before the batcher lock.
    session->FlushFinished(shared_from_this());
  }

  if (combined_error_.ok() && error_collector_.CountErrors() != 0) {
    // In the general case, the user is responsible for fetching errors from the error collector.
    // TODO: use the Combined status here, so it is easy to recognize.
    // https://github.com/YugaByte/yugabyte-db/issues/702
    combined_error_ = kGeneralErrorStatus;
  }

  RunCallback();
}

void Batcher::Run() {
  if (FLAGS_TEST_slowdown_batcher_callback_ms > 0) {
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_slowdown_batcher_callback_ms));
  }
  flush_callback_(combined_error_);
  flush_callback_ = StatusFunctor();
}

void Batcher::RunCallback() {
  VLOG_WITH_PREFIX_AND_FUNC(4) << combined_error_;

  auto* pool = client_->callback_threadpool();
  if (!pool) {
    Run();
    return;
  }
  auto* token = client_->GetOrCreateCallbackToken(pool_tag_);
  Status submit_status;
  if (token) {
    submit_status = token->Submit(shared_from_this());
  } else {
    submit_status = pool->Submit(shared_from_this());
  }
  if (!submit_status.ok()) {
    Run();
  }
}

void Batcher::FlushAsync(
    StatusFunctor callback, const IsWithinTransactionRetry is_within_transaction_retry) {
  VLOG_WITH_PREFIX_AND_FUNC(4) << "is_within_transaction_retry: " << is_within_transaction_retry;

  CHECK_EQ(state_, BatcherState::kGatheringOps);
  state_ = BatcherState::kResolvingTablets;

  const auto added_operations_count = ops_.size();

  flush_callback_ = std::move(callback);
  auto session = weak_session_.lock();

  if (session) {
    // Important to do this outside of the lock so that we don't have
    // a lock inversion deadlock -- the session lock should always
    // come before the batcher lock.
    session->FlushStarted(shared_from_this());
  }

  if (auto status = SplitOpsByPartitions(); !status.ok()) {
    combined_error_ = status;
    FlushFinished();
    return;
  }

  const auto operations_count = ops_.size();
  outstanding_lookups_ = operations_count;

  auto transaction = this->transaction();
  if (transaction) {
    if (!is_within_transaction_retry) {
      transaction->batcher_if().ExpectOperations(operations_count);
      SetSubTransactionMetadataPB(transaction->GetSubTransactionMetadataPB());
    } else if (operations_count > added_operations_count) {
      // Retried ops are already expected by the transaction, except the extra parts they were
      // split into.
      transaction->batcher_if().ExpectOperations(operations_count - added_operations_count);
    }
  }

  ops_queue_.reserve(ops_.size());
  for (auto& yb_op : ops_) {
    ops_queue_.emplace_back(yb_op, ops_queue_.size());
    auto& in_flight_op = ops_queue_.back();
    auto status = yb_op->GetPartitionKey(&in_flight_op.partition_key);

    if (status.ok() && yb_op->table()->partition_schema().IsHashPartitioning()) {
      if (in_flight_op.partition_key.empty()) {
        // Partition key is empty for advisory unlock all op(s). Instead, the tablet is set.
        if (!yb_op->read_only() &&
            yb_op->type() != YBOperation::Type::PGSQL_LOCK && !yb_op->tablet()) {
          status = STATUS_FORMAT(IllegalState, "Hash partition key is empty for $0", yb_op);
        }
      }
    }

    if (!status.ok()) {
      combined_error_ = status;
      FlushFinished();
      return;
    }
  }

  ASH_ENABLE_CONCURRENT_UPDATES();
  SET_WAIT_STATUS(YBClient_WaitingOnDocDB);
  for (auto& op : ops_queue_) {
    VLOG_WITH_PREFIX(4) << "Looking up tablet for " << op.ToString()
                        << " partition key: " << Slice(op.partition_key).ToDebugHexString();

    if (op.yb_op->tablet()) {
      TabletLookupFinished(&op, op.yb_op->tablet());
    } else {
      LookupTabletFor(&op);
    }
  }
}

Status Batcher::SplitOpsByPartitions() {
  // Ops are copied, not moved, so ops_ stays intact when splitting fails.
  std::vector<YBOperationPtr> split_ops;
  for (auto it = ops_.begin(); it != ops_.end(); ++it) {
    auto parts = VERIFY_RESULT((**it).SplitByPartitions());
    if (parts.empty()) {
      if (!split_ops.empty()) {
        split_ops.push_back(*it);
      }
      continue;
    }
    if (split_ops.empty()) {
      split_ops.reserve(ops_.size() + parts.size() - 1);
      split_ops.insert(split_ops.end(), ops_.begin(), it);
    }
    std::move(parts.begin(), parts.end(), std::back_inserter(split_ops));
  }
  if (!split_ops.empty()) {
    ops_ = std::move(split_ops);
  }
  return Status::OK();
}

bool Batcher::Has(const YBOperationPtr& yb_op) const {
  for (const auto& op : ops_) {
    if (op == yb_op) {
      return true;
    }
  }
  return false;
}

void Batcher::Add(YBOperationPtr op) {
  if (state_ != BatcherState::kGatheringOps) {
    LOG_WITH_PREFIX(DFATAL)
        << "Adding op to batcher in a wrong state: " << state_ << "\n" << GetStackTrace();
    return;
  }

  LOG_IF(FATAL, PREDICT_FALSE(!ops_.empty() && SkipIntents() != OpSkipIntents(*op)))
      << "PG should only send all skip intents ops, or all normal ops.";
  ops_.emplace_back(std::move(op));
}

void Batcher::CombineError(const InFlightOp& in_flight_op) {
  if (ClientError(in_flight_op.error) == ClientErrorCode::kTablePartitionListIsStale) {
    // MetaCache returns ClientErrorCode::kTablePartitionListIsStale error for tablet lookup request
    // in case GetTabletLocations from master returns newer version of table partitions.
    // Since MetaCache has no write access to YBTable, it just returns an error which we receive
    // here and mark the table partitions as stale, so they will be refetched on retry.
    in_flight_op.yb_op->MarkTablePartitionListAsStale();
  }

  error_collector_.AddError(in_flight_op.yb_op, in_flight_op.error);
  if (FLAGS_TEST_combine_batcher_errors) {
    if (combined_error_.ok()) {
      combined_error_ = in_flight_op.error.CloneAndPrepend(in_flight_op.ToString());
    } else if (!combined_error_.IsCombined() &&
               combined_error_.code() != in_flight_op.error.code()) {
      combined_error_ = STATUS(Combined, "Multiple failures");
    }
  }
}

void Batcher::LookupTabletFor(InFlightOp* op) {
  auto shared_this = shared_from_this();
  TracePtr trace(Trace::CurrentTrace());
  ash::WaitStateInfoPtr wait_state{ash::WaitStateInfo::CurrentWaitState()};
  SET_WAIT_STATUS(YBClient_LookingUpTablet);
  client_->data_->meta_cache_->LookupTabletByKey(
      op->yb_op->mutable_table(), op->partition_key, deadline_,
      [shared_this, op, trace, wait_state](const auto& lookup_result) {
        ADOPT_WAIT_STATE(wait_state);
        ADOPT_TRACE(trace.get());
        shared_this->TabletLookupFinished(op, lookup_result);
      },
      FailOnPartitionListRefreshed::kTrue);
}

void Batcher::TabletLookupFinished(
    InFlightOp* op, Result<internal::RemoteTabletPtr> lookup_result) {
  VLOG_WITH_PREFIX_AND_FUNC(3)
      << "Op: " << op->ToString() << ", result: " << AsString(lookup_result);

  if (lookup_result.ok()) {
    op->tablet = *lookup_result;
  } else {
    auto status = lookup_result.status();
    if (ClientError(status) == ClientErrorCode::kTablePartitionListRefreshed) {
      status = client::IsTolerantToPartitionsChange(*op->yb_op) ?
          Status::OK() :
          op->yb_op->GetPartitionKey(&op->partition_key);
      if (status.ok()) {
        LookupTabletFor(op);
        return;
      }
    }
    op->error = std::move(status);
  }
  if (--outstanding_lookups_ == 0) {
    AllLookupsDone();
  }
}

void Batcher::TransactionReady(ash::WaitStateInfoPtr wait_state, const Status& status) {
  ADOPT_WAIT_STATE(wait_state);
  SCOPED_WAIT_STATUS(OnCpu_Active);
  if (status.ok()) {
    ExecuteOperations(Initial::kFalse);
  } else {
    Abort(status);
  }
}

std::pair<std::map<PartitionKey, Status>, std::map<internal::RequestIdAllocation, Status>>
    Batcher::CollectOpsErrors() {
  std::map<PartitionKey, Status> errors_by_partition_key;
  std::map<internal::RequestIdAllocation, Status> errors_by_request;
  for (auto& op : ops_queue_) {
    if (op.tablet) {
      const auto& partition = op.tablet->partition();

      bool partition_contains_row = false;
      const auto& partition_key = op.partition_key;
      switch (op.yb_op->type()) {
        case YBOperation::QL_READ: FALLTHROUGH_INTENDED;
        case YBOperation::QL_WRITE: FALLTHROUGH_INTENDED;
        case YBOperation::PGSQL_READ: FALLTHROUGH_INTENDED;
        case YBOperation::PGSQL_WRITE: FALLTHROUGH_INTENDED;
        case YBOperation::PGSQL_LOCK: FALLTHROUGH_INTENDED;
        case YBOperation::REDIS_READ: FALLTHROUGH_INTENDED;
        case YBOperation::REDIS_WRITE: {
          partition_contains_row = partition.ContainsKey(partition_key);
          break;
        }
      }

      if (!partition_contains_row ||
          (PREDICT_FALSE(
              RandomActWithProbability(
                  FLAGS_TEST_simulate_tablet_lookup_does_not_match_partition_key_probability) &&
              op.yb_op->table()->name().namespace_name() == "yb_test"))) {
        const Schema& schema = GetSchema(op.yb_op->table()->schema());
        const auto& partition_schema = op.yb_op->table()->partition_schema();
        const auto msg = Format(
            "Row $0 not in partition $1, partition key: $2, tablet: $3",
            op.yb_op->ToString(),
            partition_schema.PartitionDebugString(partition, schema),
            Slice(partition_key).ToDebugHexString(),
            op.tablet->tablet_id());
        LOG_WITH_PREFIX(DFATAL) << msg;
        op.error = STATUS(InternalError, msg);
      } else {
        // Ensure every packed row of the op belongs to this tablet. If the op was split earlier by
        // stale cached partitions, then fail it and let the session retry it. The retry splits it
        // before the lookup refreshes the partitions, so it could take one more round.
        auto fits = op.yb_op->FitsPartition(partition);
        if (!fits.ok()) {
          op.error = fits.status();
        } else if (!*fits) {
          op.error = STATUS_EC_FORMAT(
              TryAgain, ClientError(ClientErrorCode::kTablePartitionListIsStale),
              "Operation on table $0 does not fit tablet $1, partition $2",
              op.yb_op->table()->name(), op.tablet->tablet_id(),
              op.yb_op->table()->partition_schema().PartitionDebugString(
                  partition, GetSchema(op.yb_op->table()->schema())));
        }
      }
    }

    if (!op.error.ok()) {
      errors_by_partition_key.emplace(op.partition_key, op.error);
      // Write operations under retrying with the retry batcher carry the retryable request for
      // de-duplication at server side. All operations in this batcher sharing a request should
      // be executed by a single WriteRpc.
      if (op.yb_op->retryable_request()) {
        errors_by_request.emplace(op.yb_op->retryable_request(), op.error);
      }
    }
  }

  return std::make_pair(errors_by_partition_key, errors_by_request);
}

void Batcher::AllLookupsDone() {
  // We're only ready to flush if both of the following conditions are true:
  // 1. The batcher is in the "resolving tablets" state (i.e. FlushAsync was called).
  // 2. All outstanding ops have finished lookup. Why? To avoid a situation
  //    where ops are flushed one by one as they finish lookup.
  SET_WAIT_STATUS(YBClient_WaitingOnDocDB);
  SCOPED_WAIT_STATUS(OnCpu_Active);

  if (state_ != BatcherState::kResolvingTablets) {
    LOG(DFATAL) << __func__ << " is invoked in wrong state: " << state_;
    return;
  }

  auto errors_pair = CollectOpsErrors();
  const auto& errors_by_partition_key = errors_pair.first;
  const auto& errors_by_request = errors_pair.second;

  state_ = BatcherState::kTransactionPrepare;

  VLOG_WITH_PREFIX_AND_FUNC(4) << "Number of partition keys with lookup errors: "
                               << errors_by_partition_key.size()
                               << ", ops queue: " << ops_queue_.size();

  if (!errors_by_partition_key.empty()) {
    // If some operation tablet lookup failed - set this error for all operations designated for
    // the same partition key. We are doing this to keep guarantee on the order of ops for the
    // same partition key (see InFlightOp::sequence_number_).
    // Also set this error for all operations with the same retryable request. This happens when
    // retrying a batcher, we do this to avoid the request id is marked as replicated at server
    // side before all operations with this request id are all done.
    EraseIf([this, &errors_by_partition_key, &errors_by_request](auto& op) {
      if (op.error.ok()) {
        const auto lookup_error_it = errors_by_partition_key.find(op.partition_key);
        if (lookup_error_it != errors_by_partition_key.end()) {
          op.error = lookup_error_it->second;
        } else if (op.yb_op->retryable_request()) {
          const auto lookup_error_by_request_it =
              errors_by_request.find(op.yb_op->retryable_request());
          if (lookup_error_by_request_it != errors_by_request.end()) {
            op.error = lookup_error_by_request_it->second;
          }
        }
      }
      if (!op.error.ok()) {
        this->CombineError(op);
        return true;
      }
      return false;
    }, &ops_queue_);
  }

  // Checking if ops_queue_ is empty after processing potential errors, because if some operation
  // tablet lookup failed, ops_queue_ could become empty inside `if (had_errors_) { ... }` block
  // above.
  if (ops_queue_.empty()) {
    FlushFinished();
    return;
  }

  // All operations were added, and tablets for them were resolved.
  // So we could sort them.
  std::sort(ops_queue_.begin(),
            ops_queue_.end(),
            [](const InFlightOp& lhs, const InFlightOp& rhs) {
    if (lhs.tablet.get() == rhs.tablet.get()) {
      auto lgroup = lhs.yb_op->group();
      auto rgroup = rhs.yb_op->group();
      if (lgroup != rgroup) {
        return lgroup < rgroup;
      }
      return lhs.sequence_number < rhs.sequence_number;
    }
    return lhs.tablet.get() < rhs.tablet.get();
  });

  auto group_start = ops_queue_.begin();
  auto current_group = (*group_start).yb_op->group();
  const auto* current_tablet = (*group_start).tablet.get();
  for (auto it = group_start; it != ops_queue_.end(); ++it) {
    const auto it_group = (*it).yb_op->group();
    const auto* it_tablet = (*it).tablet.get();
    const auto it_table_partition_list_version = (*it).yb_op->partition_list_version();
    if (it_table_partition_list_version.has_value() &&
        it_table_partition_list_version != it_tablet->partition_list_version()) {
      Abort(STATUS_EC_FORMAT(
          Aborted, ClientError(ClientErrorCode::kTablePartitionListVersionDoesNotMatch),
          "Operation $0 requested table partition list version $1, but ours is: $2",
          (*it).yb_op, it_table_partition_list_version.value(),
          it_tablet->partition_list_version()));
      return;
    }
    if (current_tablet != it_tablet || current_group != it_group) {
      ops_info_.groups.emplace_back(group_start, it);
      group_start = it;
      current_group = it_group;
      current_tablet = it_tablet;
    }
  }
  ops_info_.groups.emplace_back(group_start, ops_queue_.end());

  ExecuteOperations(Initial::kTrue);
}

void Batcher::ExecuteOperations(Initial initial) {
  VLOG_WITH_PREFIX_AND_FUNC(3) << "initial: " << initial;
  auto transaction = this->transaction();
  ADOPT_TRACE(transaction ? transaction->trace() : Trace::CurrentTrace());
  ops_info_.metadata.background_transaction_meta = background_transaction_meta_;
  ops_info_.metadata.object_locking_txn_meta = object_locking_txn_meta_;
  if (transaction) {
    // If this Batcher is executed in context of transaction,
    // then this transaction should initialize metadata used by RPC calls.
    //
    // If transaction is not yet ready to do it, then it will notify as via provided when
    // it could be done.
    if (!transaction->batcher_if().Prepare(
        &ops_info_, force_consistent_read_, deadline_, initial,
        std::bind(&Batcher::TransactionReady, shared_from_this(),
        ash::WaitStateInfo::CurrentWaitState(), _1))) {
      return;
    }
  } else if (read_point_ && !read_point_->GetReadTime()) {
    if (used_read_time_) {
      SetReadPointTabletReadTime(*read_point_, *used_read_time_);
      VLOG_WITH_PREFIX_AND_FUNC(3)
          << "Set used read time as a read time: " << read_point_->GetReadTime();
    } else if (force_consistent_read_) {
      if (ops_info_.groups.size() > 1) {
        // Read time is not set but consistent read from multiple tablets without
        // transaction is required. Use current time as a read time.
        // Note: read_point_ is null in case of initdb. Nothing to do in this case.
        read_point_->SetCurrentReadTime();
        VLOG_WITH_PREFIX_AND_FUNC(3)
            << "Set current read time as a read time: " << read_point_->GetReadTime();
      } else {
        // Capture used read time in case of single tablet for further requests (if any).
        is_interested_in_single_rpc_used_read_time_ = true;
      }
    }
  }

  if (state_ != BatcherState::kTransactionPrepare) {
    // Batcher was aborted.
    LOG_IF(DFATAL, state_ != BatcherState::kAborted)
        << "Batcher in a wrong state at the moment the transaction became ready: " << state_;
    return;
  }
  state_ = BatcherState::kTransactionReady;

  const bool force_consistent_read =
      force_consistent_read_ || this->transaction();

  // Use big enough value for preallocated storage, to avoid unnecessary allocations.
  boost::container::small_vector<std::shared_ptr<AsyncRpc>,
                                 InFlightOpsGroupsWithMetadata::kPreallocatedCapacity> rpcs;
  rpcs.reserve(ops_info_.groups.size());

  // Now flush the ops for each group.
  // Consistent read is not required when whole batch fits into one command.
  VLOG_WITH_PREFIX_AND_FUNC(3) << "force_consistent_read=" << force_consistent_read
                               << ", ops_info_.groups.size()=" << ops_info_.groups.size();
  const auto need_consistent_read = force_consistent_read || ops_info_.groups.size() > 1;

  // Set batcher's 'rpcs_start_time_micros_' only when it is uninitialized, i.e, only for
  // a new batcher and not a retry_batcher.
  if (Clock() && rpcs_start_time_micros() == 0) {
    SetRpcStartTime(Clock()->Now().GetPhysicalValueMicros());
  }
  auto self = shared_from_this();
  for (const auto& group : ops_info_.groups) {
    // Allow local calls for last group only.
    const auto allow_local_calls =
        (allow_local_calls_in_curr_thread_ || rpc::ScopedLocalCallsInPlace::Active()) &&
        (&group == &ops_info_.groups.back());
    auto rpc_result = CreateRpc(
        self, group.begin->tablet.get(), group, allow_local_calls, need_consistent_read);
    if (!rpc_result.ok()) {
      VLOG_WITH_PREFIX(1) << "Aborting batcher: failed to create RPC for tablet "
                          << group.begin->tablet->tablet_id() << ": " << rpc_result.status();
      Abort(rpc_result.status());
      return;
    }
    rpcs.push_back(std::move(*rpc_result));
  }

  outstanding_rpcs_.store(rpcs.size());
  for (const auto& rpc : rpcs) {
    rpc->SendRpc();
  }
}

rpc::Messenger* Batcher::messenger() const {
  return client_->messenger();
}

rpc::ProxyCache& Batcher::proxy_cache() const {
  return client_->proxy_cache();
}

YBTransactionPtr Batcher::transaction() const {
  return SkipIntents() ? nullptr : transaction_;
}

const std::string& Batcher::proxy_uuid() const {
  return client_->proxy_uuid();
}

server::Clock* Batcher::Clock() const {
  return client_->Clock();
}

RequestIdAllocation Batcher::NextRequestIdAndMinRunningRequestId() {
  return client_->NextRequestIdAndMinRunningRequestId();
}

void Batcher::RequestsFinished() {
  for (const auto& request : retryable_requests_) {
    request.allocator->Finish(request.id);
  }
}

void Batcher::MoveRequestFrom(const BatcherPtr& other, const RequestIdAllocation& request) {
  auto it = other->retryable_requests_.find(request);
  if (it == other->retryable_requests_.end()) {
    // Moved with another op of the same RPC.
    DCHECK(retryable_requests_.contains(request));
    return;
  }
  retryable_requests_.insert(other->retryable_requests_.extract(it));
}

Result<std::shared_ptr<AsyncRpc>> Batcher::CreateRpc(
    const BatcherPtr& self, RemoteTablet* tablet, const InFlightOpsGroup& group,
    const bool allow_local_calls_in_curr_thread, const bool need_consistent_read) {
  const auto& tablet_id = tablet->tablet_id();
  VLOG_WITH_PREFIX_AND_FUNC(3) << "tablet: " << tablet_id;

  CHECK(group.begin != group.end);

  // Create and send an RPC that aggregates the ops. The RPC is freed when
  // its callback completes.
  //
  // The RPC object takes ownership of the in flight ops.
  // The underlying YB OP is not directly owned, only a reference is kept.

  // Split the read operations according to consistency levels since based on consistency
  // levels the read algorithm would differ.

  AsyncRpcData data{
    .batcher = self,
    .tablet = tablet,
    .allow_local_calls_in_curr_thread = allow_local_calls_in_curr_thread,
    .need_consistent_read = need_consistent_read,
    .skip_intents = SkipIntents(),
    // Set per relation and never on colocated ones, so the ops of a group agree.
    .read_at_in_txn_limit =
        VERIFY_RESULT(GroupAgreesOn(group, OpReadAtInTxnLimit, "read_at_in_txn_limit")),
    // On the sys catalog tablet, a SERIALIZABLE transaction's forced snapshot reads and row-marked
    // reads must come in separate flushes.
    .force_snapshot_read =
        VERIFY_RESULT(GroupAgreesOn(group, OpForceSnapshotRead, "force_snapshot_read")),
    .arena = arena_,
    .ops = InFlightOps(group.begin, group.end),
    .need_metadata = group.need_metadata
  };

  const auto& first_op = group.begin->yb_op;
  auto transaction = this->transaction();
  if (transaction) {
    data.pending_async_write_op_ids =
        VERIFY_RESULT(transaction->GetAsyncWriteOpIdsForReadCheck(tablet_id));
    if (!data.pending_async_write_op_ids.empty()) {
      data.need_metadata = true;
    }
  }

  const auto op_group = first_op->group();
  switch (op_group) {
    case OpGroup::kWrite: [[fallthrough]];
    case OpGroup::kLock: [[fallthrough]];
    case OpGroup::kUnlock: {
      data.use_async_write = UseAsyncWrites(first_op->table()->table_type(), transaction.get());
      return std::make_shared<WriteRpc>(data, pool_tag_);
    }
    case OpGroup::kLeaderRead: {
      data.use_async_write = UseAsyncWrites(first_op->table()->table_type(), transaction.get());
      return std::make_shared<ReadRpc>(data, YBConsistencyLevel::STRONG, pool_tag_);
    }
    case OpGroup::kConsistentPrefixRead:
      return std::make_shared<ReadRpc>(data, YBConsistencyLevel::CONSISTENT_PREFIX, pool_tag_);
  }
  FATAL_INVALID_ENUM_VALUE(OpGroup, op_group);
}

void Batcher::AddOpCountMismatchError() {
  // TODO: how to handle this kind of error where the array of response PB's don't match
  //       the size of the array of requests. We don't have a specific YBOperation to
  //       create an error with, because there are multiple YBOps in one Rpc.
  LOG_WITH_PREFIX(DFATAL) << "Received wrong number of responses compared to request(s) sent.";
}

// Invoked when all RPCs are responded, so no other methods should be run in parallel to it.
void Batcher::Flushed(
    const InFlightOps& ops, const Status& status, FlushExtraResult flush_extra_result) {
  auto transaction = this->transaction();
  if (transaction) {
    const auto ops_will_be_retried = !status.ok() && ShouldSessionRetryError(status);
    if (!ops_will_be_retried) {
      // We don't call Transaction::Flushed for ops that will be retried within the same
      // transaction in order to keep transaction running until we finally retry all operations
      // successfully or decide to fail and abort the transaction.
      // We also don't call Transaction::Flushed for ops that have been retried, but failed during
      // the retry.
      // See comments for YBTransaction::Impl::running_requests_ and
      // YBSession::AddErrorsAndRunCallback.
      // https://github.com/yugabyte/yugabyte-db/issues/7984.
      transaction->batcher_if().Flushed(
          ops, ops_info_.metadata.subtransaction_pb, flush_extra_result.used_read_time, status);
    }
  }
  if (status.ok()) {
    for (auto& op : ops) {
      if (op.error.ok()) {
        op.yb_op->Executed();
      }
    }
    if (read_point_) {
      read_point_->UpdateClock(flush_extra_result.propagated_hybrid_time);
    }
  }

  if (--outstanding_rpcs_ == 0) {
    if (is_interested_in_single_rpc_used_read_time_ && flush_extra_result.used_read_time) {
      LOG_IF(DFATAL, used_read_time_ || ops_info_.groups.size() != 1)
          << "Unexpected state to receive used read time: used_read_time_ = "
          << AsString(used_read_time_)
          << ", groups size = " << ops_info_.groups.size();
      used_read_time_.emplace(
          ops_queue_.front().tablet->tablet_id(), flush_extra_result.used_read_time);
    }
    // A failed operation aborts the transaction, so its siblings could fail with a kAborted error,
    // which outranks the original failure. Restore the original failure for such operations.
    const auto flush_abort_cause =
        transaction ? transaction->batcher_if().FlushAbortCause() : Status::OK();
    const auto is_aborted_by_flush = [flush_aborted = !flush_abort_cause.ok()](
        const InFlightOp& op) {
      return flush_aborted && TransactionError(op.error).value() == TransactionErrorCode::kAborted;
    };
    // Restored errors go last, so the first error with the abort cause comes from an RPC that
    // actually failed: the tserver reports the relation of the first kConflict error to YSQL.
    // Ops sharing that RPC (e.g. colocated tables) all get its error and can't be told apart here.
    for (auto& op : ops_queue_) {
      if (!op.error.ok() && !is_aborted_by_flush(op)) {
        CombineError(op);
      }
    }
    for (auto& op : ops_queue_) {
      if (!op.error.ok() && is_aborted_by_flush(op)) {
        op.error = flush_abort_cause;
        CombineError(op);
      }
    }
    FlushFinished();
  }
}

void Batcher::ProcessRpcStatus(const AsyncRpc &rpc, const Status &s) {
  VLOG_WITH_PREFIX_AND_FUNC(4) << "rpc: " << AsString(rpc) << ", status: " << s;

  if (state_ != BatcherState::kTransactionReady) {
    LOG_WITH_PREFIX(DFATAL) << "ProcessRpcStatus in wrong state " << ToString(state_) << ": "
                            << rpc.ToString() << ", " << s;
    return;
  }

  TEST_SYNC_POINT("Batcher::ProcessRpcStatus1");
  TEST_SYNC_POINT("Batcher::ProcessRpcStatus2");

  auto status = s;
  if (FLAGS_TEST_fail_batcher_rpc) {
    status = STATUS(
        TryAgain, "FLAGS_TEST_fail_batcher_rpc",
        ClientError(ClientErrorCode::kTabletNotYetRunning));
  }

  if (PREDICT_FALSE(!status.ok())) {
    // Mark each of the ops as failed, since the whole RPC failed.
    for (auto& in_flight_op : rpc.ops()) {
      in_flight_op.error = status;
    }
  }
}

void Batcher::ProcessReadResponse(const ReadRpc &rpc, const Status &s) {
  ProcessRpcStatus(rpc, s);

  if (s.ok()) {
    const auto& resp = rpc.resp();
    if (resp.has_async_write_op_id()) {
      HandleAsyncWriteResponse(
          resp.async_write_op_id(), rpc.tablet(), rpc.table(), rpc.wait_state());
    }
  }
}

void Batcher::ProcessWriteResponse(const WriteRpc &rpc, const Status &s) {
  ProcessRpcStatus(rpc, s);

  if (s.ok()) {
    const auto& resp = rpc.resp();
    if (resp.has_async_write_op_id()) {
      HandleAsyncWriteResponse(
          resp.async_write_op_id(), rpc.tablet(), rpc.table(), rpc.wait_state());
    }

    if (resp.has_propagated_hybrid_time()) {
      client_->data_->UpdateLatestObservedHybridTime(resp.propagated_hybrid_time());
    }
  }

  if (!rpc.HasResponse()) {
    return;
  }

  // Check individual row errors.
  for (const auto& err_pb : rpc.resp().per_row_errors()) {
    // TODO: handle case where we get one of the more specific TS errors
    // like the tablet not being hosted?

    size_t row_index = err_pb.row_index();
    if (row_index >= rpc.ops().size()) {
      LOG_WITH_PREFIX(DFATAL)
          << "Received a per_row_error for an out-of-bound op index " << row_index
          << " (sent only " << rpc.ops().size() << " ops)\n"
          << "Response from tablet " << rpc.tablet().tablet_id() << ":\n"
          << rpc.resp().ShortDebugString();
      continue;
    }
    shared_ptr<YBOperation> yb_op = rpc.ops()[row_index].yb_op;
    VLOG_WITH_PREFIX(1) << "Error on op " << yb_op->ToString() << ": "
                        << err_pb.error().ShortDebugString();
    rpc.ops()[err_pb.row_index()].error = StatusFromPB(err_pb.error());
  }
}

double Batcher::RejectionScore(int attempt_num) {
  if (!rejection_score_source_) {
    return 0.0;
  }

  return rejection_score_source_->Get(attempt_num);
}

CollectedErrors Batcher::GetAndClearPendingErrors() {
  return error_collector_.GetAndClearErrors();
}

std::string Batcher::LogPrefix() const {
  const void* self = this;
  return Format(
      "Batcher ($0), session ($1): ", self, static_cast<void*>(weak_session_.lock().get()));
}

void Batcher::SetRpcStartTime(MicrosTime rpcs_start_time_micros) {
  DCHECK_EQ(rpcs_start_time_micros_, 0) << LogPrefix() << "rpcs_start_time_micros_ being reset.";
  rpcs_start_time_micros_ = rpcs_start_time_micros;
}

void Batcher::InitFromFailedBatcher(const BatcherPtr& failed_batcher,
                                    const CollectedErrors& errors) {
  SetDeadline(failed_batcher->deadline());
  SetRpcStartTime(failed_batcher->rpcs_start_time_micros());
  SetBuffersHolder(std::move(failed_batcher->buffers_holder_));
  for (auto& error : errors) {
    VLOG_WITH_FUNC(5) << "Retrying " << AsString(error->failed_op())
                      << " due to: " << error->status();
    const auto op = error->shared_failed_op();
    op->ResetTablet();
    // The retry batcher takes the request over, so that the failed one does not finish it.
    if (op->retryable_request()) {
      MoveRequestFrom(failed_batcher, op->retryable_request());
    }
    Add(op);
  }
  SetSubTransactionMetadataPB(failed_batcher->GetSubTransactionMetadataPB());
  used_read_time_ = std::move(failed_batcher->used_read_time_);
}

void Batcher::RecordAsyncWriteCompletion(
    const TabletId& tablet_id, const OpId& op_id, const Status& status) {
  auto transaction = this->transaction();
  if (transaction) {
    transaction->RecordAsyncWriteCompletion(tablet_id, op_id, status);
  }
}

void Batcher::WaitForAsyncWrites(const TabletId& tablet_id, StdStatusCallback&& callback) {
  auto transaction = this->transaction();
  if (!transaction) {
    callback(Status::OK());
    return;
  }
  transaction->WaitForAsyncWrites(tablet_id, std::move(callback));
}

void Batcher::HandleAsyncWriteResponse(
    const LWOpIdPB& async_write_op_id, const RemoteTablet& tablet,
    const std::shared_ptr<const YBTable>& table, const ash::WaitStateInfoPtr& wait_state) {
  // We have a async write. Record the OpId, and send a async RPC to track its completion.
  // At time of final commit, we will wait for all these async writes to complete.
  auto transaction = this->transaction();
  if (!transaction) {
    LOG_WITH_PREFIX(DFATAL) << "No transaction found for async write response";
    return;
  }

  const auto op_id = OpId::FromPB(async_write_op_id);
  if (transaction->RecordAsyncWrite(tablet.tablet_id(), op_id)) {
    // Multiple write operations can get combined into the same async write RPC resulting in
    // duplicate OpIds.
    // We need to be able to track this tablet across splits, so pass in the tablet's key_start.
    auto wait_for_async_write_rpc = std::make_shared<WaitForAsyncWriteRpc>(
        shared_from_this(), tablet.tablet_id(), tablet.partition().partition_key_start(), table,
        op_id, wait_state);
    wait_for_async_write_rpc->SendRpc();
  }
}

bool Batcher::SkipIntents() const {
  return !ops_.empty() && OpSkipIntents(*ops_.front());
}

InFlightOpsGroup::InFlightOpsGroup(const Iterator& group_begin, const Iterator& group_end)
    : begin(group_begin), end(group_end) {
}

std::string InFlightOpsGroup::ToString() const {
  return Format("{items: $0 need_metadata: $1}",
                AsString(boost::make_iterator_range(begin, end)),
                need_metadata);
}

}  // namespace internal
}  // namespace client
}  // namespace yb
