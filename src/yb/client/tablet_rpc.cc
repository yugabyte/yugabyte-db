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

#include "yb/client/tablet_rpc.h"

#include "yb/client/client-internal.h"
#include "yb/client/client.h"
#include "yb/client/client_error.h"
#include "yb/client/meta_cache.h"

#include "yb/common/transaction_error.h"
#include "yb/common/wire_protocol.h"

#include "yb/rpc/network_error.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/rpc_header.pb.h"

#include "yb/tserver/tserver_error.h"
#include "yb/tserver/tserver_service.proxy.h"
#include "yb/tserver/tserver_types.messages.h"

#include "yb/util/debug-util.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"

using std::vector;

DEFINE_test_flag(bool, assert_local_op, false,
                 "When set, we crash if we received an operation that cannot be served locally.");
DEFINE_RUNTIME_bool(update_all_tablets_upon_network_failure, true,
    "If this is enabled, then pon receiving a network error, we mark the remote server as being "
    "unreachable for all tablets in metacache, instead of the single tablet which issued the rpc.");
DEFINE_UNKNOWN_int32(force_lookup_cache_refresh_secs, 0,
    "When non-zero, specifies how often we send a "
    "GetTabletLocations request to the master leader to update the tablet replicas cache. "
    "This request is only sent if we are processing a ConsistentPrefix read.");

DEFINE_UNKNOWN_int32(lookup_cache_refresh_secs, 60, "When non-zero, specifies how often we send a "
             "GetTabletLocations request to the master leader to update the tablet replicas cache. "
             "This request is only sent if we are processing a ConsistentPrefix read and the RPC "
             "layer has determined that its view of the replicas is inconsistent with what the "
             "master has reported");
DEFINE_test_flag(int32, assert_failed_replicas_less_than, 0,
                 "If greater than 0, this process will crash if the number of failed replicas for "
                 "a RemoteTabletServer is greater than the specified number.");
DEFINE_test_flag(bool, always_return_consensus_info_for_succeeded_rpc, yb::kIsDebug,
    "If set to true, we will always pass a stale raft_config_opid_index to the request when it is "
    "possible for the request. This is turned on in debug mode to test that our metacache "
    "will always be refreshed when a successful Write/Read/TransactionStatus/GetChanges RPC "
    "responds.");
DEFINE_RUNTIME_bool(abort_txn_on_unknown_pipelined_write_outcome, true,
    "Abort the transaction when a pipelined request (a write, or a read that takes row locks or "
    "runs in serializable isolation) may have reached the leader but got no reply. The old leader "
    "may still apply it, so resending it or failing only the statement is not safe.");

DEFINE_RUNTIME_bool(enable_metacache_partial_refresh, true,
    "If set, we will attempt to refresh the tablet metadata cache with a TabletConsensusInfoPB in "
    "the tablet invoker.");
DEFINE_RUNTIME_bool(follower_reads_avoid_leader_blacklisted_tservers, false,
    "When set, follower (CONSISTENT_PREFIX) reads are not routed to tservers on the leader "
    "blacklist as long as the tablet has a replica elsewhere, so that a tserver being drained for "
    "maintenance stops receiving reads once it is blacklisted rather than once it is down. "
    "Retries are unaffected and go to the leader as before.");
TAG_FLAG(follower_reads_avoid_leader_blacklisted_tservers, advanced);

using namespace std::placeholders;

namespace yb {
namespace client {
namespace internal {

namespace {

// Whether the server may have received the request although the call got no reply.
bool ServerMayHaveRequest(const rpc::RpcController& controller) {
  const auto& call_status = controller.status();
  if (call_status.ok() || call_status.IsRemoteError()) {
    // If the server replied, its reply says what happened.
    return false;
  }
  // Otherwise it may still be handling the request.
  return call_status.IsTimedOut() || controller.WasSent();
}

} // namespace

TabletInvoker::TabletInvoker(const bool local_tserver_only,
                             const bool consistent_prefix,
                             YBClient* client,
                             rpc::RpcCommand* command,
                             TabletRpc* rpc,
                             RemoteTablet* tablet,
                             const std::shared_ptr<const YBTable>& table,
                             rpc::RpcRetrier* retrier,
                             Trace* trace,
                             master::IncludeHidden include_hidden,
                             master::IncludeDeleted include_deleted,
                             const bool fail_on_not_found)
      : client_(client),
        command_(command),
        rpc_(rpc),
        tablet_(tablet),
        tablet_id_(tablet != nullptr ? tablet->tablet_id() : std::string()),
        table_(table),
        retrier_(retrier),
        trace_(trace),
        include_hidden_(include_hidden),
        include_deleted_(include_deleted),
        local_tserver_only_(local_tserver_only),
        consistent_prefix_(consistent_prefix),
        fail_on_not_found_(fail_on_not_found) {}

TabletInvoker::~TabletInvoker() {}

void TabletInvoker::SelectTabletServerWithConsistentPrefix() {
  TRACE_TO(trace_, "SelectTabletServerWithConsistentPrefix()");
  if (FLAGS_TEST_assert_failed_replicas_less_than) {
    if (tablet_->GetNumFailedReplicas() >= FLAGS_TEST_assert_failed_replicas_less_than) {
      LOG(FATAL) << "Invalid number of failed replicas: " << tablet_->ReplicasAsString();
    }
  }

  std::vector<RemoteTabletServer*> candidates;
  if (FLAGS_follower_reads_avoid_leader_blacklisted_tservers) {
    auto leader_blacklisted = client_->data_->meta_cache_->leader_blacklisted_tservers();
    if (!leader_blacklisted->empty()) {
      current_ts_ = client_->data_->SelectTServer(
          tablet_.get(), YBClient::ReplicaSelection::CLOSEST_REPLICA, *leader_blacklisted,
          &candidates);
      if (current_ts_) {
        VLOG(1) << "Using tserver: " << yb::ToString(current_ts_)
                << " (skipped leader blacklisted replicas)";
        return;
      }
      // Every replica is leader blacklisted (e.g. RF1, or the whole cluster is being drained).
      // A read still has to go somewhere, so fall through to the regular selection.
      VLOG(1) << "All replicas of tablet " << tablet_id_ << " are leader blacklisted: "
              << AsString(*leader_blacklisted) << ", ignoring the blacklist for this read";
    }
  }
  current_ts_ = client_->data_->SelectTServer(tablet_.get(),
                                              YBClient::ReplicaSelection::CLOSEST_REPLICA, {},
                                              &candidates);
  VLOG(1) << "Using tserver: " << yb::ToString(current_ts_);
}

void TabletInvoker::SelectLocalTabletServer() {
  TRACE_TO(trace_, "SelectLocalTabletServer()");

  current_ts_ = client_->data_->meta_cache_->local_tserver();
  VLOG(1) << "Using local tserver: " << current_ts_->ToString();
}

void TabletInvoker::SelectTabletServer()  {
  TRACE_TO(trace_, "SelectTabletServer()");

  assign_new_leader_ = false;
  // Choose a destination TS according to the following algorithm:
  // 1. Select the leader, provided:
  //    a. One exists, and
  //    b. It hasn't failed, and
  //    c. It isn't currently marked as a follower.
  // 2. If there's no good leader select another replica, provided:
  //    a. It hasn't failed, and
  //    b. It hasn't rejected our write due to being a follower.
  // 3. If we're out of appropriate replicas, force a lookup to the master
  //    to fetch new consensus configuration information.
  // 4. When the lookup finishes, forget which replicas were followers and
  //    retry the write (i.e. goto 1).
  // 5. If we issue the write and it fails because the destination was a
  //    follower, remember that fact and retry the write (i.e. goto 1).
  // 6. Repeat steps 1-5 until the write succeeds, fails for other reasons,
  //    or the write's deadline expires.
  current_ts_ = tablet_->LeaderTServer();
  if (current_ts_ && followers_.count(current_ts_)) {
    VLOG(2) << "Tablet " << tablet_id_ << ": We have a follower for a leader: "
            << current_ts_->ToString();

    // Mark the node as a follower in the cache so that on the next go-round,
    // LeaderTServer() will not return it as a leader unless a full metadata
    // refresh has occurred. This also avoids LookupTabletByKey() going into
    // "fast path" mode and not actually performing a metadata refresh from the
    // Master when it needs to.
    const auto marked_as_follower = tablet_->MarkTServerAsFollower(current_ts_);
    DCHECK(marked_as_follower)
        << "Tablet " << tablet_id_ << ": Specified server not found: "
        << current_ts_->ToString() << ". Replicas: " << tablet_->ReplicasAsString();
    current_ts_ = nullptr;
  }
  if (!current_ts_) {
    // Try to "guess" the next leader.
    vector<RemoteTabletServer*> replicas;
    tablet_->GetRemoteTabletServers(&replicas);
    for (RemoteTabletServer* ts : replicas) {
      if (!followers_.count(ts)) {
        current_ts_ = ts;
        break;
      }
    }
    if (current_ts_) {
      assign_new_leader_ = true;
    } else {
      YB_LOG_EVERY_N_SECS(INFO, 1)
          << "Unable to find the leader for " << tablet_id_ << ", replicas: " << AsString(replicas)
          << ", followers: " << AsString(followers_);
    }
  } else {
    VLOG(4) << "Selected TServer " << current_ts_->ToString() << " as leader for " << tablet_id_;
  }
  VTRACE_TO(1, trace_, "Selected $0", (current_ts_ ? current_ts_->ToString() : "none"));
}

void TabletInvoker::Reset() {
  TRACE_TO(trace_, "Reset()");
  tablet_id_.clear();
  tablet_.reset();
  current_ts_ = nullptr;
  followers_.clear();
  assign_new_leader_ = false;
}

void TabletInvoker::Execute(TabletIdView tablet_id, bool leader_only) {
  if (tablet_id_.empty()) {
    if (!tablet_id.empty()) {
      tablet_id_ = tablet_id;
    } else {
      tablet_id_ = CHECK_NOTNULL(tablet_.get())->tablet_id();
    }
  }

  // Neither tablet lookups nor tablet RPCs can make progress once the client is shutting down, so
  // retrying until the operation deadline (10 minutes for YSQL by default) would only keep the
  // caller's resources pinned. E.g. a PG session's shared memory holds the request of an in-flight
  // operation, and releasing it waits for that operation, blocking the whole tserver shutdown.
  if (client_->data_->Closing()) {
    command_->Finished(STATUS(ShutdownInProgress, "Client is shutting down"));
    return;
  }

  ash::WaitStateSnapshot wait_state_snapshot;

  if (!tablet_) {
    client_->LookupTabletById(tablet_id_, table_, include_hidden_, include_deleted_,
                              retrier_->deadline(),
                              std::bind(&TabletInvoker::InitialLookupTabletDone, this,
                                  wait_state_snapshot, _1),
                              UseCache::kTrue);
    return;
  }

  if (consistent_prefix_ && !leader_only) {
    bool refresh_cache = false;
    if (PREDICT_FALSE(FLAGS_force_lookup_cache_refresh_secs > 0) &&
        MonoTime::Now().GetDeltaSince(tablet_->full_refresh_time()).ToSeconds() >
        FLAGS_force_lookup_cache_refresh_secs) {

      refresh_cache = true;

      VLOG(1) << "Updating tablet " << tablet_->tablet_id() << " replicas cache "
              << "force_lookup_cache_refresh_secs: " << FLAGS_force_lookup_cache_refresh_secs
              << ". " << MonoTime::Now().GetDeltaSince(tablet_->full_refresh_time()).ToSeconds()
              << " seconds since the last update. Replicas in current cache: "
              << tablet_->ReplicasAsString();
    } else if (FLAGS_lookup_cache_refresh_secs > 0 &&
               MonoTime::Now().GetDeltaSince(tablet_->full_refresh_time()).ToSeconds() >
               FLAGS_lookup_cache_refresh_secs &&
               !tablet_->IsReplicasCountConsistent()) {
      refresh_cache = true;
      VLOG(1) << "Updating tablet " << tablet_->tablet_id() << " replicas cache "
              << "force_lookup_cache_refresh_secs: " << FLAGS_force_lookup_cache_refresh_secs
              << ". " << MonoTime::Now().GetDeltaSince(tablet_->full_refresh_time()).ToSeconds()
              << " seconds since the last update. Replicas in current cache: "
              << tablet_->ReplicasAsString();
    }


    if (refresh_cache) {
      // Otherwise a failure of this lookup would be blamed on the previous attempt's TServer.
      current_ts_ = nullptr;
      client_->LookupTabletById(tablet_id_,
                                table_,
                                include_hidden_,
                                include_deleted_,
                                retrier_->deadline(),
                                std::bind(&TabletInvoker::LookupTabletCb, this,
                                    wait_state_snapshot, _1),
                                UseCache::kFalse);
      return;
    }
  }

  // Sets current_ts_.
  if (local_tserver_only_) {
    SelectLocalTabletServer();
  } else if (consistent_prefix_ && !leader_only) {
    SelectTabletServerWithConsistentPrefix();
  } else {
    SelectTabletServer();
  }

  // If we've tried all replicas, force a lookup to the master to find the
  // new leader. This relies on some properties of LookupTabletByKey():
  // 1. The fast path only works when there's a non-failed leader (which we
  //    know is untrue here).
  // 2. The slow path always fetches consensus configuration information and
  //    updates the looked-up tablet.
  // Put another way, we don't care about the lookup results at all; we're
  // just using it to fetch the latest consensus configuration information.
  //
  if (!current_ts_) {
    client_->LookupTabletById(tablet_id_,
                              table_,
                              include_hidden_,
                              include_deleted_,
                              retrier_->deadline(),
                              std::bind(&TabletInvoker::LookupTabletCb, this,
                                  wait_state_snapshot, _1),
                              UseCache::kTrue);
    return;
  }

  // Make sure we have a working proxy before sending out the RPC.
  auto status = current_ts_->InitProxy(client_);

  // Fail to a replica in the event of a DNS resolution failure.
  if (!status.ok()) {
    status = FailToNewReplica(status);
    if (!status.ok()) {
      command_->Finished(status);
    }
    return;
  }

  VLOG(2) << "Tablet " << tablet_id_ << ": Sending " << command_->ToString() << " to replica "
          << current_ts_->ToString();
  int64_t opid_index = client_->GetRaftConfigOpidIndex(tablet_id_);
  rpc_->SetRequestRaftConfigOpidIndex(opid_index);

  // Keep a refon trace, since it is possible that we receive reply before returning from async rpc,
  // destroying us.
  auto trace = trace_;
  TRACE_TO(trace, "SendRpcToTserver");
  ADOPT_TRACE(trace);
  rpc_->SendRpcToTserver(retrier_->attempt_num());
  TRACE_TO(trace, "RpcDispatched Asynchronously");
}

Status TabletInvoker::FailToNewReplica(const Status& reason,
                                       tserver::TabletServerErrorPB_Code error_code,
                                       bool consensus_info_refresh_succeeded) {
  TRACE_TO(trace_, "FailToNewReplica($0)", reason.ToString());
  if (error_code == tserver::TabletServerErrorPB::STALE_FOLLOWER) {
    VLOG(1) << "Stale follower for " << command_->ToString() << " just retry";
  } else if (error_code == tserver::TabletServerErrorPB::NOT_THE_LEADER) {
    VLOG(1) << "Not the leader for " << command_->ToString()
            << " retrying with a different replica";
    // In the past we were marking a replica as failed whenever an error was returned. The problem
    // with this approach is that not all type of errors mean that the replica has failed. Some
    // errors like NOT_THE_LEADER are only specific to certain type of requests (Write and
    // UpdateTransaction RPCs), but other type of requests don't need to be sent to the leader
    // (consistent prefix reads). So instead of marking a replica as failed for all the RPCs (since
    // the RemoteTablet object is shared across all the rpcs in the same batcher), this remote
    // tablet server is marked as a follower so that it's not used during a retry for requests that
    // need to contact the leader only. This has the same effect as marking the replica as failed
    // for this specific RPC, but without affecting other RPCs.

    // If RefreshMetaCacheWithResponse returns true it means the meta-cache information for this
    // tablet is successfully refreshed using the tablet_consensus_info, so we need to clear the
    // followers set to let tablet invoker use our latest leader tablet peer that has just been
    // refreshed.
    if (consensus_info_refresh_succeeded) {
      TEST_SYNC_POINT_CALLBACK(
          "CDCSDKMetaCacheRefreshTest::Refresh", &consensus_info_refresh_succeeded);
      followers_.clear();
    } else {
      followers_.emplace(
          current_ts_,
          FollowerData{
              .status = STATUS(IllegalState, "Not the leader"), .time = CoarseMonoClock::now()});
    }
  } else if (current_ts_) {
    VLOG(1) << "Failing " << command_->ToString() << " to a new replica: " << reason
            << ", old replica: " << yb::ToString(current_ts_);

    if (FLAGS_update_all_tablets_upon_network_failure &&
        rpc::NetworkError(reason) == rpc::NetworkErrorCode::kConnectFailed) {
      YB_LOG_EVERY_N_SECS(WARNING, 1) << "Marking TServer " << current_ts_->ToString()
                                      << " as unreachable due to " << reason.ToString();
      client_->data_->meta_cache_->MarkTSFailed(current_ts_, reason);
    }

    bool found = !tablet_ || tablet_->MarkReplicaFailed(current_ts_, reason);
    if (!found) {
      // Its possible that current_ts_ is not part of replicas if RemoteTablet.Refresh() is invoked
      // which updates the set of replicas.
      LOG(WARNING) << "Tablet " << tablet_id_ << ": Unable to mark replica "
                   << current_ts_->ToString()
                   << " as failed. Replicas: " << tablet_->ReplicasAsString();
    }
  } else {
    // A failed tablet lookup reaches here via Done() before any TServer was selected, so there is
    // no replica to blame; just retry.
    VLOG(1) << "Retrying " << command_->ToString() << " with no replica selected: " << reason;
  }
  auto status = retrier_->DelayedRetry(command_, reason);
  if (!status.ok()) {
    LOG(WARNING) << "Failed to schedule retry on new replica: " << status;
  }
  return status;
}

bool TabletInvoker::Done(Status* status) {
  TRACE_TO(trace_, "Done($0)", status->ToString(false));
  ADOPT_TRACE(trace_);

  bool assign_new_leader = assign_new_leader_;
  assign_new_leader_ = false;
  if (status->IsAborted() || retrier_->finished()) {
    if (status->ok()) {
      *status = retrier_->controller().status();
      if (status->ok()) {
        *status = STATUS(Aborted, "Retrier finished");
      }
    }
    TRACE_TO(trace_, "Done($0)", status->ToString(false));
    return true;
  }

  // Prefer early failures over controller failures.
  if (status->ok() && retrier_->HandleResponse(command_, status)) {
    return false;
  }

  // We are shutting down. Fail the rpc immediately.
  if (status->IsShutdownInProgress() || status->IsAborted()) {
    rpc_->Failed(*status);
    return true;
  }

  bool consensus_info_refresh_succeeded = false;
  if (status->ok() && FLAGS_enable_metacache_partial_refresh) {
    consensus_info_refresh_succeeded = rpc_->RefreshMetaCacheWithResponse();
    TEST_SYNC_POINT_CALLBACK(
        "TabletInvoker::RefreshFinishedWithOkRPCResponse", &consensus_info_refresh_succeeded);
  }

  if (FLAGS_abort_txn_on_unknown_pipelined_write_outcome && rpc_->AppliedBeforeReplication() &&
      ServerMayHaveRequest(retrier_->controller())) {
    // The server may still early-apply this request, leaving intents that no log entry backs once
    // it loses leadership. The transaction must not commit with these, so abort the transaction.
    if (tablet_ && current_ts_) {
      tablet_->MarkReplicaFailed(current_ts_, *status);
    }
    *status = status->CloneAndAddErrorCode(TransactionError(TransactionErrorCode::kAborted))
        .CloneAndAddErrorCode(ClientError(ClientErrorCode::kPipelinedWriteOutcomeUnknown));
    FailRpc(status);
    return true;
  }

  // Failover to a replica in the event of any network failure.
  //
  // TODO: This is probably too harsh; some network failures should be
  // retried on the current replica.
  if (status->IsNetworkError()) {
    // The whole operation is completed if we can't schedule a retry.
    return !FailToNewReplica(*status).ok();
  }

  // Prefer controller failures over response failures.
  auto rsp_err = status->ok() ? rpc_->response_error() : nullptr;
  auto error_code = ErrorCode(rsp_err);
  {
    Status resp_error_status = ErrorStatus(rsp_err);
    if (status->ok() && !resp_error_status.ok()) {
      *status = resp_error_status;
    } else if (status->IsRemoteError()) {
      if (!resp_error_status.ok()) {
        *status = resp_error_status;
      } else {
        const auto* error = retrier_->controller().error_response();
        if (error &&
            (error->code() == rpc::ErrorStatusPB::FATAL_SERVER_SHUTTING_DOWN ||
             error->code() == rpc::ErrorStatusPB::ERROR_NO_SUCH_SERVICE)) {
          *status = STATUS(ServiceUnavailable, error->message());
        }
      }
    }
  }

  const bool is_tablet_split = error_code == tserver::TabletServerErrorPB::TABLET_SPLIT;
  if (is_tablet_split || ClientError(*status) == ClientErrorCode::kTablePartitionListIsStale) {
    // Replace status error with TryAgain, so upper layer retry request after refreshing
    // table partitioning metadata.
    *status = status->CloneAndReplaceCode(Status::kTryAgain);
    if (is_tablet_split) {
      tablet_->MarkAsSplit();
    }
    rpc_->Failed(*status);
    return true;
  }

  // Oops, we failed over to a replica that wasn't a LEADER. Unlikely as
  // we're using consensus configuration information from the master, but still possible
  // (e.g. leader restarted and became a FOLLOWER). Try again.
  //
  // TODO: IllegalState is obviously way too broad an error category for
  // this case.
  if (status->IsIllegalState() || status->IsServiceUnavailable() || status->IsAborted() ||
      status->IsLeaderNotReadyToServe() || status->IsLeaderHasNoLease() ||
      IsTabletConsideredNotFound(error_code, *status) ||
      IsTabletConsideredNonLeader(error_code, *status) ||
      (status->IsTimedOut() && CoarseMonoClock::Now() < retrier_->deadline())) {
    VLOG(4) << "Retryable failure: " << *status << ", response: " << AsString(rsp_err);

    const bool leader_is_not_ready =
        error_code == tserver::TabletServerErrorPB::LEADER_NOT_READY_TO_SERVE ||
        status->IsLeaderNotReadyToServe();

    // If the leader just is not ready - let's retry the same tserver.
    // Else the leader became a follower and must be reset on retry.
    if (!leader_is_not_ready) {
      followers_.emplace(current_ts_, FollowerData {
        .status = *status,
        .time = CoarseMonoClock::now()
      });
    }

    if (PREDICT_FALSE(FLAGS_TEST_assert_local_op) && current_ts_->IsLocal() &&
        status->IsIllegalState()) {
      CHECK(false) << "Operation is not local";
    }

    // If only local tserver is requested and it is not the leader, respond error and done.
    // Otherwise, continue below to retry.
    // TODO(tsplit): At the moment it's not possible to identify if status->IsIllegalState() due
    // to any type of failure or because the tablet is in SHUTDOWN state. If tablet is in SHUTDOWN
    // state the RPC should be retried as if tablet is not found.
    // Refer to https://github.com/yugabyte/yugabyte-db/issues/16846
    if (local_tserver_only_ && current_ts_->IsLocal() && status->IsIllegalState()) {
      rpc_->Failed(*status);
      return true;
    }

    if (fail_on_not_found_ && IsTabletConsideredNotFound(error_code, *status)) {
      rpc_->Failed(*status);
      return true;
    }

    if (status->IsIllegalState() || IsTabletConsideredNotFound(error_code, *status) ||
        IsTabletConsideredNonLeader(error_code, *status)) {
      // The whole operation is completed if we can't schedule a retry.
      return !FailToNewReplica(*status, error_code, consensus_info_refresh_succeeded).ok();
    } else {
      tserver::TabletServerDelay delay(*status);
      auto retry_status = delay.value().Initialized()
          ? retrier_->DelayedRetry(command_, *status, delay.value())
          : retrier_->DelayedRetry(command_, *status);
      if (!retry_status.ok()) {
        command_->Finished(retry_status);
      }
    }
    return false;
  }

  if (!status->ok()) {
    if (status->IsTimedOut()) {
      VLOG(1) << "Call to " << yb::ToString(tablet_) << " timed out. Marking replica "
              << yb::ToString(current_ts_) << " as failed.";
      if (tablet_ != nullptr && current_ts_ != nullptr) {
        tablet_->MarkReplicaFailed(current_ts_, *status);
      }
    }
    FailRpc(status);
  } else if (assign_new_leader && current_ts_) {
    bool assigned = tablet_->MarkTServerAsLeader(current_ts_);
    LOG_IF(INFO, !assigned)
        << "Unable to mark as leader: " << current_ts_->ToString() << " for "
        << tablet_->ToString();
  }
  int attempt_num = retrier_->attempt_num();
  TEST_SYNC_POINT_CALLBACK("TabletInvoker::Done", &attempt_num);

  return true;
}

void TabletInvoker::FailRpc(Status* status) {
  if (status->IsTimedOut()) {
    // Keep the root cause from earlier attempts, e.g. "Connection refused", unless
    // RpcRetrier::DoRetry already appended it to the deadline message.
    const auto& last_error = retrier_->last_error();
    if (!last_error.ok() && !last_error.IsTimedOut() &&
        status->message().ToBuffer().find(last_error.ToString()) == std::string::npos) {
      *status = status->CloneAndAppend(last_error.ToString());
    }
  }
  std::string current_ts_string;
  if (current_ts_) {
    current_ts_string = Format("on tablet server $0", *current_ts_);
  } else {
    current_ts_string = "(no tablet server available)";
  }
  Status log_status = status->CloneAndPrepend(
      Format("Failed $0 to tablet $1 $2 after $3 attempt(s)",
             command_->ToString(),
             tablet_id_,
             current_ts_string,
             retrier_->attempt_num()));
  if (status->IsTryAgain() || status->IsExpired() || status->IsAlreadyPresent()) {
    YB_LOG_EVERY_N_SECS(INFO, 1) << log_status;
  } else {
    YB_LOG_EVERY_N_SECS(WARNING, 1) << log_status;
  }
  rpc_->Failed(*status);
}

void TabletInvoker::InitialLookupTabletDone(
    ash::WaitStateSnapshot snapshot, const Result<RemoteTabletPtr>& result) {
  VLOG(1) << "InitialLookupTabletDone(" << result << ")";

  ADOPT_WAIT_STATE(snapshot.wait_state);
  SET_WAIT_STATUS_FROM_SNAPSHOT(snapshot);

  if (result.ok()) {
    tablet_ = *result;
    Execute(std::string());
  } else {
    command_->Finished(result.status());
  }
}

bool TabletInvoker::IsLocalCall() const {
  return current_ts_ != nullptr && current_ts_->IsLocal();
}

bool TabletInvoker::RefreshTabletInfoWithConsensusInfo(
    const tserver::TabletConsensusInfoPB& tablet_consensus_info) {
    return client_->RefreshTabletInfoWithConsensusInfo(tablet_consensus_info);
}

bool TabletInvoker::RefreshTabletInfoWithConsensusInfo(
    const tserver::LWTabletConsensusInfoPB& tablet_consensus_info) {
    return client_->RefreshTabletInfoWithConsensusInfo(tablet_consensus_info);
}

std::shared_ptr<tserver::TabletServerServiceProxy> TabletInvoker::proxy() const {
  return current_ts_->proxy();
}

::yb::HostPort TabletInvoker::ProxyEndpoint() const {
  return current_ts_->ProxyEndpoint();
}

void TabletInvoker::LookupTabletCb(
    ash::WaitStateSnapshot snapshot, const Result<RemoteTabletPtr>& result) {
  VLOG_WITH_FUNC(1) << AsString(result) << ", command: " << command_->ToString()
                    << ", retrier: " << retrier_->ToString();

  ADOPT_WAIT_STATE(snapshot.wait_state);
  SET_WAIT_STATUS_FROM_SNAPSHOT(snapshot);

  if (result.ok()) {
#ifndef DEBUG
    TRACE_TO(trace_, Format("LookupTabletCb($0)", *result));
#else
    TRACE_TO(trace_, "LookupTabletCb(OK)");
#endif
  } else {
    TRACE_TO(trace_, "LookupTabletCb($0)", result.status().ToString(false));
  }

  // We should retry the RPC regardless of the outcome of the lookup, as
  // leader election doesn't depend on the existence of a master at all.
  // Unless we know that this status is persistent.
  // For instance if tablet was deleted, we would always receive "Deleted".
  if (!result.ok() &&
      (result.status().IsNotFound() || result.status().IsDeleted() ||
       ClientError(result.status()) == ClientErrorCode::kTablePartitionListIsStale)) {
    command_->Finished(result.status());
    return;
  }

  // Retry() imposes a slight delay, which is desirable in a lookup loop,
  // but unnecessary the first time through. Seeing as leader failures are
  // rare, perhaps this doesn't matter.
  followers_.clear();
  auto retry_status = retrier_->DelayedRetry(
      command_, result.ok() ? Status::OK() : result.status());
  if (!retry_status.ok()) {
    command_->Finished(!result.ok() ? result.status() : retry_status);
  }
}

std::string TabletInvoker::FollowerData::ToString() const {
  return Format("{ status: $0 time: $1 }", status, CoarseMonoClock::now() - time);
}

Status ErrorStatus(const tserver::TabletServerErrorPB* error) {
  return error == nullptr ? Status::OK()
                          : StatusFromPB(error->status());
}

Status ErrorStatus(const tserver::LWTabletServerErrorPB* error) {
  return error == nullptr ? Status::OK()
                          : StatusFromPB(error->status());
}

Status ErrorStatus(TabletServerErrorPtr error) {
  if (error.is_lightweight()) {
    return ErrorStatus(error.lightweight());
  }
  return ErrorStatus(error.protobuf());
}

tserver::TabletServerErrorPB_Code ErrorCode(const tserver::TabletServerErrorPB* error) {
  return error == nullptr ? tserver::TabletServerErrorPB::UNKNOWN_ERROR
                          : error->code();
}

tserver::TabletServerErrorPB_Code ErrorCode(const tserver::LWTabletServerErrorPB* error) {
  return error == nullptr ? tserver::TabletServerErrorPB::UNKNOWN_ERROR
                          : error->code();
}

tserver::TabletServerErrorPB_Code ErrorCode(TabletServerErrorPtr error) {
  if (error.is_lightweight()) {
    return ErrorCode(error.lightweight());
  }
  return ErrorCode(error.protobuf());
}

} // namespace internal
} // namespace client
} // namespace yb
