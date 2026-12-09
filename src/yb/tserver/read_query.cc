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

#include "yb/tserver/read_query.h"

#include "yb/common/row_mark.h"
#include "yb/common/schema.h"
#include "yb/common/transaction.h"
#include "yb/common/txn_error_injection.h"
#include "yb/common/ysql_utils.h"

#include "yb/common/transaction_error.h"
#include "yb/dockv/doc_key.h"

#include "yb/gutil/bind.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/qlexpr/index.h"

#include "yb/rpc/sidecars.h"

#include "yb/tablet/operations/write_operation.h"
#include "yb/tablet/read_result.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_metrics.h"
#include "yb/tablet/transaction_participant.h"
#include "yb/tablet/write_query.h"

#include "yb/tserver/service_util.h"
#include "yb/tserver/tablet_server_interface.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver.messages.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/debug-util.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/flags.h"
#include "yb/util/range.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"

using namespace std::literals;

DEFINE_test_flag(bool, pause_pgsql_read_intents_before_submit, false,
    "Pause the intent write of YSQL reads that carry a YSQL lease stamp and take row locks or run "
    "under serializable isolation, before it is submitted.");

DEFINE_test_flag(bool, pause_pgsql_read_before_ysql_lease_check, false,
    "Pause YSQL reads that carry a YSQL lease stamp after they are executed and before the stamp "
    "is checked.");

DEFINE_test_flag(int32, transactional_read_delay_ms, 0,
                 "Amount of time to delay between transaction status check and reading start.");

DEFINE_test_flag(int32, simulate_time_out_failures_msecs, 0, "If greater than 0, we will randomly "
                 "mark read requests as timed out and sleep for the specificed amount of time by "
                 "this flag to simulate time out failures. The requester will mark the timed out "
                 "replica as failed, and its periodic refresh mechanism for the lookup cache will "
                 "mark them as available.");

DEFINE_test_flag(bool, assert_reads_served_by_follower, false, "If set, we verify that the "
                 "consistency level is CONSISTENT_PREFIX, and that this server is not the leader "
                 "for the tablet");

DEFINE_RUNTIME_bool(parallelize_read_ops, true,
    "Controls whether multiple (Redis) read ops that are present in a operation "
    "should be executed in parallel.");
TAG_FLAG(parallelize_read_ops, advanced);

DEFINE_RUNTIME_bool(ysql_follower_reads_avoid_waiting_for_safe_time, true,
    "Controls whether ysql follower reads that specify a not-yet-safe read time "
    "should be rejected. This will force them to go to the leader, which will likely be "
    "faster than waiting for safe time to catch up.");
TAG_FLAG(ysql_follower_reads_avoid_waiting_for_safe_time, advanced);

DEFINE_test_flag(bool, disable_index_birth_time_check, false,
    "If set, don't reject reads at ysql index when read time < index birth time.");

DECLARE_bool(backfill_index_check_snapshot_too_old);
DECLARE_uint32(max_pending_async_write_checks_per_tablet);

namespace yb {
namespace tserver {

namespace {

// Whether the database of YSQL table table_id is the target of automatic mode xCluster replication.
// The namespace id comes from the table id, since tablet metadata may not have it.
Result<bool> IsXClusterAutomaticModeTarget(TabletServerIf& server, const TableId& table_id) {
  return server.IsXClusterAutomaticModeTarget(
      VERIFY_RESULT(GetNamespaceIdFromYsqlTableId(table_id)));
}

void HandleRedisReadRequestAsync(
    tablet::AbstractTablet* tablet,
    const docdb::ReadOperationData& read_operation_data,
    const RedisReadRequestMsg* redis_read_request,
    RedisResponseMsg* response,
    const std::function<void(const Status& s)>& status_cb) {
  status_cb(tablet->HandleRedisReadRequest(read_operation_data, *redis_read_request, response));
}

Result<IsolationLevel> GetIsolationLevel(
    const ReadRequestMsg& req, TabletServerIf* server, TabletPeerTablet* peer_tablet) {
  if (!req.has_transaction()) {
    return IsolationLevel::NON_TRANSACTIONAL;
  }

  // Unfortunately, determining the isolation level is not as straightforward as it seems. All but
  // the first request to a given tablet by a particular transaction assume that the tablet already
  // has the transaction metadata, including the isolation level, and those requests expect us to
  // retrieve the isolation level from that metadata. Failure to do so was the cause of a
  // serialization anomaly tested by TestOneOrTwoAdmins
  // (https://github.com/yugabyte/yugabyte-db/issues/1572).

  const auto& transaction = req.transaction();
  if (transaction.has_isolation()) {
    // This must be the first request to this tablet by this particular transaction.
    return transaction.isolation();
  }
  *peer_tablet = VERIFY_RESULT(LookupTabletPeer(server->tablet_peer_lookup(), req.tablet_id()));
  return peer_tablet->tablet->GetIsolationLevel(transaction);
}

class ReadQuery : public std::enable_shared_from_this<ReadQuery>, public rpc::ThreadPoolTask {
 public:
  ReadQuery(
      TabletServerIf* server, ReadTabletProvider* read_tablet_provider, const ReadRequestMsg* req,
      ReadResponseMsg* resp, rpc::RpcContext context)
      : server_(*server),
        read_tablet_provider_(*read_tablet_provider),
        req_(req),
        resp_(resp),
        context_(std::move(context)),
        tablet_consensus_info_(nullptr) {}

  void Perform() {
    RespondIfFailed(DoPerform());
  }

  void RespondIfFailed(const Status& status) {
    if (!status.ok()) {
      RespondFailure(PreferLeaderNotReady(status));
    }
  }

  void RespondFailure(const Status& status) {
    SetupErrorAndRespond(resp_->mutable_error(), status, &context_);
  }

  virtual ~ReadQuery() = default;

 private:
  struct ReadRestartInfo {
    ReadHybridTime restart_time;
    KeyBuffer key;
  };

  Status DoPerform();

  // Maps a read failure to LEADER_NOT_READY_TO_SERVE when this peer is a strong-read (leader)
  // target that is not yet a ready leader, preferring that retryable status over the original
  // failure.
  Status PreferLeaderNotReady(const Status& status);

  // Picks read based for specified read context.
  Status DoPickReadTime(server::Clock* clock);

  // Returns the tablet safe time, waiting for it to reach min_allowed if necessary.
  Result<HybridTime> SafeTime(HybridTime min_allowed = HybridTime::kMin) const;

  // Waits for the tablet safe time to reach the read time.
  // Fails for follower reads that avoid waiting, to redirect them to the leader.
  Status WaitForSafeTime();

  bool transactional() const;

  tablet::Tablet* tablet() const;

  // Returns tablet metrics, or nullptr for system tablets.
  tablet::TabletMetrics* metrics() const;

  ReadRestartInfo FormReadRestartInfo(const ReadRestartData& read_restart_data) const;

  Status PickReadTime(server::Clock* clock);

  bool IsForBackfill() const;
  bool IsPgsqlFollowerReadAtAFollower() const;

  // Read implementation. If restart is required returns restart time, in case of success
  // returns invalid ReadHybridTime. Otherwise returns error status.
  Result<ReadRestartInfo> DoRead();
  Result<ReadRestartInfo> DoReadImpl();

  void InjectReadRestart(ReadRestartInfo* result);

  Status Complete();

  void UpdateConsistentPrefixMetrics();

  // Used when we write intents during read, i.e. for serializable isolation.
  // We cannot proceed with read from completion callback, to avoid holding
  // replica state lock for too long.
  // So ThreadPool is used to proceed with read.
  void Run() override {
    auto status = PickReadTime(server_.Clock());
    if (status.ok()) {
      status = Complete();
    }
    RespondIfFailed(status);
  }

  void Done(const Status& status) override {
    RespondIfFailed(status);
    retained_self_ = nullptr;
  }

  TabletServerIf& server_;
  ReadTabletProvider& read_tablet_provider_;
  const ReadRequestMsg* req_;
  ReadResponseMsg* resp_;
  rpc::RpcContext context_;

  // Token from ReadTabletProvider::AdmitRead. Destroying it releases this read's admission, so it
  // must outlive the asynchronous part of the read -- hence a member rather than a local.
  std::shared_ptr<void> admission_;

  std::shared_ptr<tablet::AbstractTablet> abstract_tablet_;
  // Leader tablet peer resolved for this read, populated progressively as the read path narrows it
  // down (initial metadata lookup, leader lookup, or the serving-tablet fallback). Retained so the
  // leader-readiness check and the consensus-info lookup can reuse it without a second lookup.
  LeaderTabletPeer leader_peer_;

  ReadHybridTime read_time_;
  HybridTime safe_ht_to_read_;
  ReadHybridTime used_read_time_;
  tablet::RequireLease require_lease_ = tablet::RequireLease::kFalse;
  LWHostPortPB* host_port_pb_;
  bool allow_retry_ = false;
  bool reading_from_non_leader_ = false;
  RequestScope request_scope_;
  std::shared_ptr<ReadQuery> retained_self_;
  std::shared_ptr<TabletConsensusInfoPB> tablet_consensus_info_;
  // Op id of the async locking write issued by this read, applied to resp_ after the read
  // completes since Complete() clears resp_ on each attempt.
  OpId async_write_op_id_;
};

bool ReadQuery::transactional() const {
  return abstract_tablet_->IsTransactionalRequest(req_->pgsql_batch_size() > 0);
}

tablet::Tablet* ReadQuery::tablet() const {
  return down_cast<tablet::Tablet*>(abstract_tablet_.get());
}

tablet::TabletMetrics* ReadQuery::metrics() const {
  return abstract_tablet_->system() ? nullptr : tablet()->metrics();
}

Result<HybridTime> ReadQuery::SafeTime(HybridTime min_allowed) const {
  return abstract_tablet_->SafeTime(require_lease_, min_allowed, context_.GetClientDeadline());
}

Status ReadQuery::WaitForSafeTime() {
  if (safe_ht_to_read_ < read_time_.read) {
    if (!allow_retry_ && IsPgsqlFollowerReadAtAFollower() &&
        FLAGS_ysql_follower_reads_avoid_waiting_for_safe_time) {
      // The read time was specified by the client, so it could retry at the leader instead of
      // waiting for the safe time to catch up, which may be better for follower reads.
      // When the read time was picked on this tserver (allow_retry_), the client has nothing to
      // retry with, so wait even at a follower.
      return STATUS(IllegalState, "Requested read time is not safe at this follower.");
    }
    auto* metrics = this->metrics();
    MonoTime start_time;
    if (metrics) {
      start_time = MonoTime::Now();
    }
    TEST_SYNC_POINT("ReadQuery::WaitForSafeTime");
    safe_ht_to_read_ = VERIFY_RESULT(SafeTime(read_time_.read));
    if (metrics) {
      auto safe_time_wait = MonoTime::Now() - start_time;
      metrics->Increment(
          tablet::TabletEventStats::kReadTimeWait,
          make_unsigned(safe_time_wait.ToMicroseconds()));
    }
  }
  return Status::OK();
}

ReadQuery::ReadRestartInfo ReadQuery::FormReadRestartInfo(
    const ReadRestartData& read_restart_data) const {
  return ReadRestartInfo{
    read_time_.FormRestartReadHybridTime(read_restart_data.restart_time, safe_ht_to_read_),
    read_restart_data.key
  };
}

Status ReadQuery::PickReadTime(server::Clock* clock) {
  auto result = DoPickReadTime(clock);
  if (!result.ok()) {
    TRACE(result.ToString());
  }
  return result;
}

bool ReadQuery::IsForBackfill() const {
  if (req_->pgsql_batch_size() > 0) {
    if (req_->pgsql_batch().front().is_for_backfill()) {
      // Currently, read requests for backfill should only come by themselves, not in batches.
      DCHECK_EQ(req_->pgsql_batch_size(), 1);
      return true;
    }
  }
  // YCQL doesn't send read RPCs for scanning the indexed table and instead directly reads using
  // iterator, so there's no equivalent logic for YCQL here.
  return false;
}

Status ReadQuery::PreferLeaderNotReady(const Status& status) {
  // A failed strong (leader) read may mean this peer has just won an election but not yet committed
  // its term's NoOp: it has not applied the operations replicated in the previous term, so an
  // in-flight transaction's first write on the tablet (which carries its metadata record, including
  // the isolation level) is not visible yet. That surfaces as a terminal "transaction aborted"
  // error, which READ COMMITTED cannot retry once rows have been sent to the client. If this peer
  // is not a ready leader, prefer the retryable LEADER_NOT_READY_TO_SERVE, so the client retries
  // and succeeds once the NoOp is committed and the metadata has been applied. A genuine failure on
  // a ready leader is returned unchanged.
  //
  // A known leader_term means the leader-readiness check already ran (and passed) on the read path,
  // so the failure is genuine and there is nothing to re-check.
  if (req_->consistency_level() != YBConsistencyLevel::STRONG || !leader_peer_.peer ||
      leader_peer_.leader_term != OpId::kUnknownTerm) {
    return status;
  }
  auto leader_status = ResultToStatus(LeaderTerm(*leader_peer_.peer));
  return leader_status.ok() ? status : leader_status;
}

// TODO: DoPerform is too long to follow. Split it up, e.g. move out the request checks and the
// intent write for locking and serializable reads.
Status ReadQuery::DoPerform() {
  if (req_->include_trace()) {
    context_.EnsureTraceCreated();
  }
  ADOPT_TRACE(context_.trace());
  TRACE("Start Read");
  TRACE_EVENT1("tserver", "TabletServiceImpl::Read", "tablet_id", req_->tablet_id().ToBuffer());

  // Held for the life of this ReadQuery, which covers the scan and the encoding of the
  // response -- the work an admission limit exists to bound. It does not cover sending the
  // response, which RespondSuccess queues with the RPC layer for the reactor to write: a
  // send that takes a long time holds an RPC buffer, not taking up an admission slot. Storing
  // this in a local variable would release it when this function returns, which is too early,
  // since a read can reschedule itself while waiting for safe time.
  admission_ = VERIFY_RESULT(read_tablet_provider_.AdmitRead(*req_));

  IsolationLevel isolation_level;
  {
    // GetIsolationLevel looks up the tablet peer before resolving the transaction metadata, so keep
    // it (even when resolution fails) in leader_peer_ for PreferLeaderNotReady and the
    // consensus-info lookup below to reuse without a second lookup. A leader lookup below fills in
    // the term.
    TabletPeerTablet peer_tablet;
    auto isolation_level_result = GetIsolationLevel(*req_, &server_, &peer_tablet);
    leader_peer_.FillTabletPeer(std::move(peer_tablet));
    isolation_level = VERIFY_RESULT(std::move(isolation_level_result));
  }
  if (isolation_level != IsolationLevel::NON_TRANSACTIONAL) {
    if (PREDICT_FALSE(FLAGS_TEST_transactional_read_delay_ms > 0)) {
      SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_transactional_read_delay_ms));
    }

#if defined(DUMP_READ)
    if (req->pgsql_batch().size() > 0) {
      LOG(INFO) << CHECK_RESULT(FullyDecodeTransactionId(req->transaction().transaction_id()))
                << " READ: " << req->pgsql_batch(0).partition_column_values(0).value().int32_value()
                << ", " << isolation_level;
    }
#endif
  }

  const auto force_snapshot_read = req_->force_snapshot_read();
  if (force_snapshot_read && !req_->has_read_time()) {
    return STATUS(IllegalState, "Forced snapshot read requires a read time");
  }
  const auto serializable_isolation =
      isolation_level == IsolationLevel::SERIALIZABLE_ISOLATION && !force_snapshot_read;

  // Get the most restrictive row mark present in the batch of PostgreSQL requests.
  // TODO: rather handle individual row marks once we start batching read requests (issue #2495)
  auto batch_row_mark = RowMarkType::ROW_MARK_ABSENT;
  for (const auto& pg_req : req_->pgsql_batch()) {
    auto current_row_mark = GetRowMarkTypeFromPB(pg_req);
    if (IsValidRowMarkType(current_row_mark)) {
      if (!req_->has_transaction()) {
        return STATUS(
            NotSupported, "Read request with row mark types must be part of a transaction",
            TabletServerError(TabletServerErrorPB::OPERATION_NOT_SUPPORTED));
      }
      batch_row_mark = GetStrongestRowMarkType({current_row_mark, batch_row_mark});
    }
  }
  const auto has_row_mark = IsValidRowMarkType(batch_row_mark);
  if (force_snapshot_read && has_row_mark) {
    return STATUS(IllegalState, "Forced snapshot read can't take row locks");
  }

  const auto has_pending_async_writes = !req_->pending_async_write_op_ids().empty() ||
                                        req_->has_deprecated_pending_async_write_op_id();
  if (serializable_isolation || has_row_mark || has_pending_async_writes) {
    // At this point we expect that we don't have pure read serializable transactions, and always
    // write read intents to detect conflicts with other writes. Reuse the peer already resolved
    // above (LookupLeaderTablet looks one up itself when it is absent, e.g. when the transaction
    // carried its isolation inline) and fill in its term.
    leader_peer_ = VERIFY_RESULT(LookupLeaderTablet(
        server_.tablet_peer_lookup(), req_->tablet_id(), resp_,
        TabletPeerTablet{leader_peer_.peer, leader_peer_.tablet}));
    abstract_tablet_ = VERIFY_RESULT(leader_peer_.peer->shared_tablet());

    if (serializable_isolation || has_row_mark) {
      // Serializable read adds intents, i.e. writes data.
      // We should check for memory pressure in this case.
      RETURN_NOT_OK(CheckWriteThrottling(req_->rejection_score(), leader_peer_.peer.get()));
    }

    // The client had in-flight async write(s) on this tablet - verify this leader has them.
    if (!req_->pending_async_write_op_ids().empty()) {
      const auto max_checks = FLAGS_max_pending_async_write_checks_per_tablet;
      if (req_->pending_async_write_op_ids().size() > max_checks) {
        return STATUS_EC_FORMAT(
            InvalidArgument, TransactionError(TransactionErrorCode::kAborted),
            "Tablet $0: read carries $1 pending async write checks, more than the maximum of $2",
            leader_peer_.peer->tablet_id(), req_->pending_async_write_op_ids().size(), max_checks)
            .CloneAndAddErrorCode(TabletServerError(TabletServerErrorPB::ASYNC_WRITE_LOST));
      }
      for (const auto& op_id : req_->pending_async_write_op_ids()) {
        RETURN_NOT_OK(leader_peer_.peer->VerifyAsyncWriteReceived(OpId::FromPB(op_id)));
      }
    } else if (req_->has_deprecated_pending_async_write_op_id()) {
      // (DEPRECATE_EOL 2.31) Old clients send only the earliest term's fence and rely on the
      // server rejecting a write from two or more terms ago.
      RETURN_NOT_OK(leader_peer_.peer->VerifyAsyncWriteReceived(
          OpId::FromPB(req_->deprecated_pending_async_write_op_id()),
          tablet::AllowLogLookup::kFalse));
    }
  } else {
    abstract_tablet_ = VERIFY_RESULT(read_tablet_provider_.GetTabletForRead(
        req_->tablet_id(), leader_peer_.peer, req_->consistency_level(),
        AllowSplitTablet::kFalse, resp_));
    leader_peer_.leader_term = OpId::kUnknownTerm;
  }

  CatalogVersionChecker catalog_version_checker(server_);
  for (const auto& pg_req : req_->pgsql_batch()) {
    RETURN_NOT_OK(catalog_version_checker(pg_req));
  }

  if (req_->consistency_level() == YBConsistencyLevel::CONSISTENT_PREFIX) {
    if (abstract_tablet_) {
      tablet()->metrics()->Increment(
          tablet::TabletCounters::kConsistentPrefixReadRequests);
    }
  }

  // For virtual tables held at master the tablet peer may not be found.
  if (!leader_peer_.peer) {
    leader_peer_.peer = ResultToValue(
        server_.tablet_peer_lookup()->GetServingTablet(req_->tablet_id()), {});
  }
  auto tablet_peer = leader_peer_.peer;

  if (tablet_peer) {
    tablet_consensus_info_ = GetTabletConsensusInfoFromTabletPeer(tablet_peer);
  } else {
    if (abstract_tablet_ && abstract_tablet_->system()) {
      // Get tablet consensus info from system catalog tablet if we found a system tablet,
      // but no tablet_peer is found. Because the tablet_peer_lookup will return NOT_FOUND
      // for a virtual system tablet that is not the SysCatalogTablet. However, since the
      // virtual tablets have the same consensus state, we can get their tablet_consensus_info
      // via the SysCatalogTablet.
      auto sys_catalog_tablet_peer =
          server_.tablet_peer_lookup()->GetServingTablet(Slice(master::kSysCatalogTabletId));
      if (sys_catalog_tablet_peer) {
        tablet_consensus_info_ =
            GetTabletConsensusInfoFromTabletPeer(sys_catalog_tablet_peer.get());
      }
    }
  }
  reading_from_non_leader_ = tablet_peer && !CheckPeerIsLeader(*tablet_peer).ok();
  if (PREDICT_FALSE(FLAGS_TEST_assert_reads_served_by_follower)) {
    CHECK_NE(req_->consistency_level(), YBConsistencyLevel::STRONG)
        << "--TEST_assert_reads_served_by_follower is true but consistency level is "
           "invalid: YBConsistencyLevel::STRONG";
    CHECK(reading_from_non_leader_)
        << "--TEST_assert_reads_served_by_follower is true but read is being served by "
        << " peer " << tablet_peer->permanent_uuid() << " which is the leader for tablet "
        << req_->tablet_id();
  }

  if (!abstract_tablet_->system() && tablet()->metadata()->hidden()) {
    return STATUS(
        NotFound, "Tablet not found", req_->tablet_id(),
        TabletServerError(TabletServerErrorPB::TABLET_NOT_FOUND));
  }

  if (FLAGS_TEST_simulate_time_out_failures_msecs > 0 && RandomUniformInt(0, 10) < 2) {
    LOG(INFO) << "Marking request as timed out for test: " << req_->ShortDebugString();
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_simulate_time_out_failures_msecs));
    return STATUS(TimedOut, "timed out for test");
  }

  if (server_.Clock()) {
    server::UpdateClock(*req_, server_.Clock());
  }

  // safe_ht_to_read is used only for read restart, so if read_time is valid, then we would respond
  // with "restart required".
  read_time_ = ReadHybridTime::FromReadTimePB(*req_);

  allow_retry_ = !read_time_;
  require_lease_ = tablet::RequireLease(req_->consistency_level() == YBConsistencyLevel::STRONG);
  // TODO: should check all the tables referenced by the requests to decide if it is transactional.
  const bool transactional = this->transactional();

  // Should not pick read time for serializable isolation, since it is picked after read intents
  // are added. Also conflict resolution for serializable isolation should be done without read time
  // specified. So we use max hybrid time for conflict resolution in such case.
  // It was implemented as part of #655.
  //
  // Similarly, for explicit row locking, if no read time is specified by the query layer, we can
  // avoid picking one before conflict resolution. Instead we can pick one while reading i.e., after
  // writing intents (see PickReadTime() in Run()). This helps in Wait-on-Conflict concurrency
  // control mode by allowing retrying of conflict resolution on the tserver once the waiting
  // transaction exits a wait queue, instead of throwing a kConflict error and expecting the query
  // layer to maybe retry. It also helps retry kReadRestart errors which might occur during the
  // reading phase in the context of this operation.
  if (!serializable_isolation && !has_row_mark) {
    RETURN_NOT_OK(PickReadTime(server_.Clock()));
  }

  if (transactional) {
    // TODO(wait-queues) -- having this RequestScope live during conflict resolution may prevent
    // intent cleanup for any transactions resolved after this is created and before it's destroyed.
    // This may be especially problematic for operations which need to wait, as their waiting may
    // now cause intents_db scans to become less performant. Moving this initialization to only
    // cover cases where we avoid writes may cause inconsistency issues, as exposed by
    // PgOnConflictTest.OnConflict which fails if we move this code below.
    request_scope_ = VERIFY_RESULT(RequestScope::Create(
        tablet()->transaction_participant(), /* allow_when_closing= */ false));
    // Serial number is used to check whether this operation was initiated before
    // transaction status request. So we should initialize it as soon as possible.
    read_time_.serial_no = request_scope_.request_id();
  }

  const auto& remote_address = context_.remote_address();
  host_port_pb_ = req_->arena().NewArenaObject<LWHostPortPB>();
  host_port_pb_->dup_host(remote_address.address().to_string());
  host_port_pb_->set_port(remote_address.port());

  if (serializable_isolation || has_row_mark) {
    tserver::WriteResponseMsg* response = nullptr;
    const bool use_async_write = req_->use_async_write();
    if (use_async_write) {
      response = req_->arena().ArenaObjectFactory();
    }
    auto query = std::make_unique<tablet::WriteQuery>(
        leader_peer_.leader_term, context_.GetClientDeadline(), leader_peer_.peer.get(),
        leader_peer_.tablet, nullptr /* rpc_context */, response);

    auto& write = *query->operation().AllocateRequest();
    if (use_async_write) {
      query->set_use_async_write(true);
    }
    auto& write_batch = *write.mutable_write_batch();
    *write_batch.mutable_transaction() = req_->transaction();
    if (has_row_mark) {
      write_batch.set_row_mark_type(batch_row_mark);
      query->set_read_time(read_time_);
    }
    write.ref_unused_tablet_id(""); // For backward compatibility.
    write_batch.set_deprecated_may_have_metadata(true);
    write.set_batch_idx(req_->batch_idx());
    // The read intents and row locks are a write by the read's session: refuse them like one.
    if (req_->has_ysql_lease_stamp()) {
      *write.mutable_ysql_lease_stamp() = req_->ysql_lease_stamp();
    }
    if (req_->has_subtransaction() && req_->subtransaction().has_subtransaction_id()) {
      write_batch.mutable_subtransaction()->set_subtransaction_id(
          req_->subtransaction().subtransaction_id());
    }
    if (req_->has_start_time_micros()) {
      query->SetRequestStartUs(req_->start_time_micros());
    }
    // TODO(dtxn) write request id

    RETURN_NOT_OK(leader_peer_.tablet->CreateReadIntents(
        isolation_level, req_->transaction(), req_->subtransaction(),
        req_->ql_batch(), req_->pgsql_batch(), &write_batch));

    query->AdjustYsqlQueryTransactionality(req_->pgsql_batch_size());

    query->set_callback([peer = leader_peer_.peer, self = shared_from_this(), response]
        (const Status& status) {
      if (!status.ok()) {
        self->RespondFailure(status);
      } else {
        if (response && response->has_async_write_op_id()) {
          self->async_write_op_id_ = OpId::FromPB(response->async_write_op_id());
        }
        self->retained_self_ = self;
        peer->Enqueue(self.get());
      }
    });
    if (req_->has_ysql_lease_stamp()) {
      TEST_PAUSE_IF_FLAG(TEST_pause_pgsql_read_intents_before_submit);
    }
    leader_peer_.peer->WriteAsync(std::move(query));
    return Status::OK();
  }

  return Complete();
}

Status ReadQuery::DoPickReadTime(server::Clock* clock) {
  const auto read_time_was_empty = !read_time_;
  safe_ht_to_read_ = VERIFY_RESULT(SafeTime());
  if (read_time_was_empty) {
    // If the read time is not specified, then it is a single-shard read.
    // So we should restart it in server in case of failure.
    read_time_.read = safe_ht_to_read_;
    if (transactional()) {
      read_time_.global_limit = clock->MaxGlobalNow();
      read_time_.local_limit = std::min(safe_ht_to_read_, read_time_.global_limit);

      VLOG(1) << "Read time: " << read_time_.ToString();
    } else {
      read_time_.local_limit = read_time_.read;
      read_time_.global_limit = read_time_.read;
    }
    if (auto* metrics = this->metrics()) {
      metrics->Increment(tablet::TabletCounters::kPickReadTimeOnDocDB);
    }
  } else {
    // Read query is allowed to ignore ambiguity window for writes that
    // occur after this moment.
    if (safe_ht_to_read_ < read_time_.local_limit) {
      read_time_.local_limit = safe_ht_to_read_;
    }
    RETURN_NOT_OK(WaitForSafeTime());
  }
  return Status::OK();
}

bool ReadQuery::IsPgsqlFollowerReadAtAFollower() const {
  return reading_from_non_leader_ &&
         (!req_->pgsql_batch().empty() &&
          req_->consistency_level() == YBConsistencyLevel::CONSISTENT_PREFIX);
}

Status ReadQuery::Complete() {
  for (;;) {
    resp_->Clear();
    context_.sidecars().Reset();
    VLOG(1) << "Read time: " << read_time_ << ", safe: " << safe_ht_to_read_;
    auto result = VERIFY_RESULT(DoRead());
    if (!result.restart_time && ShouldInjectReadRestart(read_time_)) {
      InjectReadRestart(&result);
    }
    // A deferred read can wait for a future read time after GetTabletForRead accepted a parent.
    // If the split completes during that wait, the parent cannot contain writes routed to its
    // children below the requested read time. Returning its rows would therefore make the same
    // snapshot change between statements. Report TABLET_SPLIT so the client retries on children.
    if (!result.restart_time && !abstract_tablet_->system()) {
      auto split_status = CheckTabletNotSplit(*tablet());
      if (!split_status.ok()) {
        resp_->Clear();
        context_.sidecars().Reset();
        return split_status;
      }
    }
    if (allow_retry_ && read_time_ && read_time_ == result.restart_time) {
      YB_LOG_EVERY_N_SECS(DFATAL, 5)
          << __func__ << ", restarting read with the same read time: " << result.restart_time;
      allow_retry_ = false;
    }
    read_time_ = result.restart_time;
    // If read was successful, then restart time is invalid. Finishing.
    // (If a read restart was requested, then read_time would be set to the time at which we have
    // to restart.)
    if (!read_time_) {
      // allow_retry means that the read time was not set in the request and therefore we can
      // retry read restarts on the tablet server.
      if (!allow_retry_) {
        auto local_limit = std::min(safe_ht_to_read_, used_read_time_.global_limit);
        resp_->set_local_limit_ht(local_limit.ToUint64());
      }
      break;
    }
    if (!allow_retry_) {
      // If the read time is specified, then we read as part of a transaction. So we should restart
      // whole transaction. In this case we report restart time and abort reading.
      resp_->Clear();
      auto restart_read_time = resp_->mutable_restart_read_time();
      restart_read_time->set_read_ht(read_time_.read.ToUint64());
      restart_read_time->set_deprecated_max_of_read_time_and_local_limit_ht(
          read_time_.local_limit.ToUint64());
      restart_read_time->set_local_limit_ht(read_time_.local_limit.ToUint64());
      // Global limit is ignored by caller, so we don't set it.
      tablet()->metrics()->Increment(tablet::TabletCounters::kRestartReadRequests);
      resp_->dup_restart_read_key(dockv::SubDocKey::DebugSliceToString(result.key.AsSlice()));
      break;
    }

    if (CoarseMonoClock::now() > context_.GetClientDeadline()) {
      TRACE("Read timed out");
      return STATUS(TimedOut, "Read timed out");
    }

    // The restart read time could be taken from a transaction commit time, which could be above
    // the tablet safe time. Wait for the safe time to reach the restart read time, otherwise the
    // retried read could miss replicated but not yet applied writes with lower hybrid times.
    RETURN_NOT_OK(WaitForSafeTime());
  }
  // Set here since the loop above clears resp_ on each attempt.
  if (!async_write_op_id_.empty()) {
    async_write_op_id_.ToPB(resp_->mutable_async_write_op_id());
  }

  if (req_->include_trace() && Trace::CurrentTrace() != nullptr) {
    resp_->dup_trace_buffer(Trace::CurrentTrace()->DumpToString(true));
  }

  // In case read time was not specified (i.e. allow_retry is true)
  // we just picked a read time and we should communicate it back to the caller.
  if (allow_retry_) {
    used_read_time_.ToPB(resp_->mutable_used_read_time());
  }

  // Useful when debugging transactions
#if defined(DUMP_READ)
  if (read_context->req->has_transaction() && read_context->req->pgsql_batch().size() == 1 &&
      read_context->req->pgsql_batch()[0].partition_column_values().size() == 1 &&
      read_context->resp->pgsql_batch().size() == 1 &&
      read_context->resp->pgsql_batch()[0].rows_data_sidecar() == 0) {
    auto txn_id = CHECK_RESULT(FullyDecodeTransactionId(
        read_context->req->transaction().transaction_id()));
    auto value_slice = read_context->context->RpcSidecar(0).as_slice();
    auto num = BigEndian::Load64(value_slice.data());
    std::string result;
    if (num == 0) {
      result = "<NONE>";
    } else if (num == 1) {
      auto len = BigEndian::Load64(value_slice.data() + 14) - 1;
      result = Slice(value_slice.data() + 22, len).ToBuffer();
    } else {
      result = value_slice.ToDebugHexString();
    }
    auto key = read_context->req->pgsql_batch(0).partition_column_values(0).value().int32_value();
    LOG(INFO) << txn_id << " READ DONE: " << key << " = " << result;
  }
#endif
  if (tablet_consensus_info_ && req_->has_raft_config_opid_index() &&
      req_->raft_config_opid_index() <
          tablet_consensus_info_.get()->consensus_state().config().committed_op_index()) {
    resp_->mutable_tablet_consensus_info()->CopyFrom(*tablet_consensus_info_.get());
  }

  MakeRpcOperationCompletionCallback(std::move(context_), resp_, server_.Clock())(Status::OK());
  TRACE("Done Read");

  return Status::OK();
}

Result<ReadQuery::ReadRestartInfo> ReadQuery::DoRead() {
  Result<ReadRestartInfo> result{ReadRestartInfo{}};
  {
    LongOperationTracker long_operation_tracker("Read", 1s);
    result = DoReadImpl();
  }
  // Check transaction is still alive in case read was successful
  // and data has been written earlier into current tablet in context of current transaction.
  const auto* transaction =
      req_->has_transaction() ? &req_->transaction() : nullptr;
  if (result.ok() && transaction && transaction->isolation() == NON_TRANSACTIONAL) {
    const auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(transaction->transaction_id()));
    auto& txn_participant = *tablet()->transaction_participant();
    RETURN_NOT_OK(txn_participant.CheckAborted(txn_id));
  }
  return result;
}

void ReadQuery::InjectReadRestart(ReadRestartInfo* result) {
  *result = FormReadRestartInfo(ReadRestartData{
      InjectedReadRestartTime(read_time_, safe_ht_to_read_), {}});
  VLOG(3) << "Injected read restart: " << result->restart_time;
}

Result<ReadQuery::ReadRestartInfo> ReadQuery::DoReadImpl() {
  docdb::ReadOperationData read_operation_data = {
    .deadline = context_.GetClientDeadline(),
    .read_time = {},
  };

  tablet::ScopedReadOperation read_tx;
  if (IsForBackfill()) {
    if (PREDICT_TRUE(FLAGS_backfill_index_check_snapshot_too_old)) {
      // Register the fixed backfill read time with the retention policy.  This rejects the read
      // with SnapshotTooOld if the history cutoff has already advanced past the read time (reading
      // anyway can silently return garbage-collected state and build an incorrect index) and
      // prevents compaction from garbage-collecting history past the read time for the duration of
      // this request.  Note the index table is exempted from the SnapshotTooOld check while its
      // backfill is in progress because it retains delete markers (see #30329).  This read is of
      // the indexed table, which has no such retention, so the check applies.
      auto read_tx_result = tablet::ScopedReadOperation::Create(
          abstract_tablet_.get(), require_lease_, read_time_);
      if (!read_tx_result.ok()) {
        if (read_tx_result.status().IsSnapshotTooOld()) {
          tablet()->metrics()->Increment(
              tablet::TabletCounters::kBackfillReadsRejectedBelowHistoryCutoff);
        }
        LOG(WARNING) << "Rejecting index backfill read at " << read_time_ << ": "
                     << read_tx_result.status();
        return read_tx_result.status();
      }
      read_tx = std::move(*read_tx_result);
      read_operation_data.read_time = read_tx.read_time();
    } else {
      read_operation_data.read_time = read_time_;
    }
  } else {
    if (!read_time_) {
      LOG(DFATAL) << "Read time must be picked by now!";
      tablet()->metrics()->Increment(tablet::TabletCounters::kPickReadTimeOnDocDB);
    }
    read_tx = VERIFY_RESULT(
        tablet::ScopedReadOperation::Create(abstract_tablet_.get(), require_lease_, read_time_));
    read_operation_data.read_time = read_tx.read_time();
  }
  if (req_->has_transaction()) {
    const auto& transaction = req_->transaction();
    if (transaction.is_read_only_historical_committed_txn() && transaction.has_transaction_id() &&
        !transaction.transaction_id().empty()) {
      // Historical reads of a committed txn's own writes need the intents DB even when no
      // transactions are currently running (MinRunningHybridTime == kMax).
      read_operation_data.use_ht_file_filter = false;
    }
  }
  used_read_time_ = read_operation_data.read_time;
  if (!req_->redis_batch().empty()) {
    // Assert the primary table is a redis table.
    DCHECK_EQ(abstract_tablet_->table_type(), TableType::REDIS_TABLE_TYPE);
    auto count = req_->redis_batch_size();
    std::vector<Status> rets(count);
    CountDownLatch latch(count);
    size_t idx = 0;
    for (const auto& redis_read_req : req_->redis_batch()) {
      Status &failed_status_ = rets[idx];
      auto cb = [&latch, &failed_status_] (const Status &status) -> void {
                  if (!status.ok())
                    failed_status_ = status;
                  latch.CountDown(1);
                };
      auto func = Bind(
          &HandleRedisReadRequestAsync,
          Unretained(abstract_tablet_.get()),
          read_operation_data,
          &redis_read_req,
          Unretained(resp_->add_redis_batch()),
          cb);

      Status s;
      bool run_async = FLAGS_parallelize_read_ops && (idx != count - 1);
      if (run_async) {
        s = server_.tablet_manager()->read_pool()->SubmitClosure(func);
      }

      if (!s.ok() || !run_async) {
        func.Run();
      }
      ++idx;
    }
    latch.Wait();
    std::vector<Status> failed;
    for (auto& status : rets) {
      if (!status.ok()) {
        failed.push_back(status);
      }
    }
    if (failed.size() == 0) {
      // TODO(dtxn) implement read restart for Redis.
      return ReadRestartInfo();
    } else if (failed.size() == 1) {
      return failed[0];
    } else {
      return STATUS(Combined, VectorToString(failed));
    }
  }

  if (!req_->ql_batch().empty()) {
    // Assert the primary table is a YQL table.
    DCHECK_EQ(abstract_tablet_->table_type(), TableType::YQL_TABLE_TYPE);
    auto* mutable_req = const_cast<ReadRequestMsg*>(req_);
    for (auto& ql_read_req : *mutable_req->mutable_ql_batch()) {
      // Update the remote endpoint.
      ql_read_req.ref_remote_endpoint(host_port_pb_);
      ql_read_req.ref_proxy_uuid(mutable_req->proxy_uuid());

      tablet::QLReadRequestResult result(req_->arena());
      TRACE("Start HandleQLReadRequest");
      RETURN_NOT_OK(abstract_tablet_->HandleQLReadRequest(
          read_operation_data, ql_read_req, req_->transaction(), &result,
          &context_.sidecars().Start()));
      TRACE("Done HandleQLReadRequest");
      if (result.read_restart_data.is_valid()) {
        return FormReadRestartInfo(result.read_restart_data);
      }
      result.response->set_rows_data_sidecar(
          narrow_cast<int32_t>(context_.sidecars().Complete()));
      resp_->mutable_ql_batch()->push_back_ref(result.response);
    }
    return ReadRestartInfo();
  }

  if (!req_->pgsql_batch().empty()) {
    size_t total_num_rows_read = 0;
    auto* metadata = tablet()->metadata();
    for (const auto& pgsql_read_req : req_->pgsql_batch()) {
      auto request_table_info = VERIFY_RESULT(metadata->GetTableInfo(pgsql_read_req.table_id()));
      // For colocated secondary index scans, the inner nested index_request targets the index.
      auto table_info = pgsql_read_req.has_index_request()
          ? VERIFY_RESULT(metadata->GetTableInfo(pgsql_read_req.index_request().table_id()))
          : request_table_info;
      if (table_info->index_info && read_time_ &&
          PREDICT_TRUE(!FLAGS_TEST_disable_index_birth_time_check)) {
        // Reject reads arriving at index with a read time earlier than the index birth time.
        // TODO(#33155): birth_time of a regular index isn't set on an xCluster automatic-mode
        // target (where backfill is replicated from the source).
        // TODO(#38694): Such a target builds a vector index itself, but reads it at the xCluster
        // safe time, which stays below the index birth time until the DDL is processed. So the
        // check is skipped there too.
        const auto birth_time = table_info->index_info->birth_time();
        const auto birth_time_state = table_info->index_info->birth_time_state();
        VLOG(1) << "Index read birth-time guard: index_table=" << table_info->table_id
                << " birth_time=" << birth_time
                << " retain_delete_markers="
                << table_info->schema().table_properties().retain_delete_markers()
                << " birth_time_state=" << IndexInfoPB::BirthTimeState_Name(birth_time_state)
                << " read_time=" << read_time_.read;
        if (birth_time && read_time_.read < birth_time &&
            !(table_info->index_info->is_vector_index() &&
              VERIFY_RESULT(IsXClusterAutomaticModeTarget(server_, table_info->table_id)))) {
          return STATUS(
              SnapshotTooOld,
              Format("Query read time < index birth time: $0 < [$1] $2",
                     read_time_.read, table_info->table_id, birth_time),
              TransactionError(TransactionErrorCode::kSnapshotTooOld));
        }
        // birth_time is not set yet but is still coming: birth_time_state is a PENDING state (for
        // both the backfill and nonconcurrent paths) from index creation until birth_time is
        // finalized. Reject reads with a retryable error meanwhile rather than serve a
        // possibly-incomplete index. retain_delete_markers is a legacy fallback for backfilled
        // indexes created before birth_time_state existed (or while its AutoFlag was off).
        //
        // The transaction that created a nonconcurrently built index is exempt: it wrote the
        // index, so the index is complete for it, and the index only becomes final once that
        // transaction commits.
        const auto retain_delete_markers =
            table_info->schema().table_properties().retain_delete_markers();
        const auto read_by_creating_txn =
            birth_time_state == IndexInfoPB::BIRTH_TIME_PENDING_DDL_COMMIT &&
            !retain_delete_markers && req_->has_transaction() &&
            !table_info->index_info->birth_time_pending_txn_id().empty() &&
            req_->transaction().transaction_id() ==
                table_info->index_info->birth_time_pending_txn_id();
        if (!birth_time && !read_by_creating_txn &&
            (birth_time_state != IndexInfoPB::BIRTH_TIME_FINAL || retain_delete_markers)) {
          return STATUS_FORMAT(
              LeaderNotReadyToServe,
              "Index table $0 birth time not yet finalized locally",
              table_info->table_id);
        }
      }
      tablet::PgsqlReadRequestResult result(resp_->arena(), &context_.sidecars().Start());
      TRACE("Start HandlePgsqlReadRequest");
      RETURN_NOT_OK(abstract_tablet_->HandlePgsqlReadRequest(
          read_operation_data, !allow_retry_ /* is_explicit_request_read_time */,
          request_table_info, pgsql_read_req, req_->transaction(), req_->subtransaction(),
          &result));

      total_num_rows_read += result.num_rows_read;

      TRACE("Done HandlePgsqlReadRequest");
      if (result.read_restart_data.is_valid()) {
        return FormReadRestartInfo(result.read_restart_data);
      }
      result.response->set_rows_data_sidecar(
          narrow_cast<int32_t>(context_.sidecars().Complete()));
      resp_->mutable_pgsql_batch()->push_back_ref(result.response);
    }

    // Checked after the reads, so that no result is returned if this server's lease, or the
    // issuing session's lease epoch, stopped being valid while they ran.
    if (req_->has_ysql_lease_stamp()) {
      TEST_PAUSE_IF_FLAG(TEST_pause_pgsql_read_before_ysql_lease_check);
      RETURN_NOT_OK(CheckYsqlLeaseStamp(server_, req_->ysql_lease_stamp()));
    }

    if (req_->consistency_level() == YBConsistencyLevel::CONSISTENT_PREFIX &&
        total_num_rows_read > 0) {
      tablet()->metrics()->IncrementBy(
          tablet::TabletCounters::kPgsqlConsistentPrefixReadRows, total_num_rows_read);
    }
    return ReadRestartInfo();
  }

  if (abstract_tablet_->table_type() == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    return STATUS(NotSupported, "Transaction status table does not support read");
  }

  return ReadRestartInfo();
}

} // namespace

void PerformRead(
    TabletServerIf* server, ReadTabletProvider* read_tablet_provider,
    const ReadRequestMsg* req, ReadResponseMsg* resp, rpc::RpcContext context) {
  auto read_query = std::make_shared<ReadQuery>(
      server, read_tablet_provider, req, resp, std::move(context));
  read_query->Perform();
}

}  // namespace tserver
}  // namespace yb
