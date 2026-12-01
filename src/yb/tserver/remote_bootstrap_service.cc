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

#include "yb/tserver/remote_bootstrap_service.h"

#include <algorithm>
#include <iomanip>
#include <string>
#include <vector>

#include "yb/ash/wait_state.h"

#include "yb/common/wire_protocol.h"

#include "yb/consensus/log.h"
#include "yb/consensus/log_reader.h"
#include "yb/consensus/log_util.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/ref_counted.h"

#include "yb/rpc/rpc_context.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/tablet_peer_lookup.h"

#include "yb/util/crc.h"
#include "yb/util/fault_injection.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"

using std::string;

using namespace std::literals;

// Note, this macro assumes the existence of a local var named 'context'.
#define RPC_RETURN_APP_ERROR(app_err, message, s) \
  do { \
    SetupErrorAndRespond(&context, app_err, message, s); \
    return; \
  } while (false)

#define RPC_RETURN_NOT_OK(expr, app_err, message) \
  do { \
    auto&& s = (expr); \
    if (!s.ok()) { \
      RPC_RETURN_APP_ERROR(app_err, message, MoveStatus(s)); \
    } \
  } while (false)

DEFINE_RUNTIME_AUTO_uint64_DO_NOT_USE(remote_bootstrap_idle_timeout_ms, kLocalVolatile,
    static_cast<uint64_t>(2 * yb::MonoTime::kMillisecondsPerHour),
    static_cast<uint64_t>(3 * yb::MonoTime::kMillisecondsPerMinute),
    "Amount of time without activity before a remote bootstrap session which hasn't yet fetched "
    "all data (hasn't called EndRemoteBootstrapSession) will expire, in millis.");
TAG_FLAG(remote_bootstrap_idle_timeout_ms, hidden);

DEFINE_RUNTIME_uint64(remote_bootstrap_successful_session_idle_timeout_ms,
    2 * yb::MonoTime::kMillisecondsPerHour,
    "Amount of time without activity before a remote bootstrap session that has fetched all data "
    "(has called EndRemoteBootstrapSession, but not RemoveRemoteBootstrapSession yet) will expire, "
    "in millis. Since the local bootstrap at the RBS dest might take a while, especially if the "
    "the tablet is large, this flag is set in order of hrs.");
TAG_FLAG(remote_bootstrap_successful_session_idle_timeout_ms, hidden);

DEFINE_UNKNOWN_uint64(remote_bootstrap_timeout_poll_period_ms, 10000,
              "How often the remote_bootstrap service polls for expired "
              "remote bootstrap sessions, in millis");
TAG_FLAG(remote_bootstrap_timeout_poll_period_ms, hidden);

DEFINE_test_flag(double, fault_crash_on_handle_rb_fetch_data, 0.0,
                 "Fraction of the time when the tablet will crash while "
                 "servicing a RemoteBootstrapService FetchData() RPC call.");

DEFINE_test_flag(uint64, delay_end_rbs_session_ms, 0,
                 "Number of seconds to sleep before we return from end rbs request.");

DEFINE_test_flag(uint64, inject_latency_before_fetch_data_secs, 0,
                 "Number of seconds to sleep before we call FetchData.");

DEFINE_test_flag(double, fault_crash_on_rbs_anchor_register, 0.0,
    "Fraction of the time when the peer will crash while "
    "servicing a RemoteBootstrapServiceImpl::RegisterLogAnchor() RPC call.");

DEFINE_test_flag(double, fault_crash_leader_while_handling_end_rbs_request, 0.0,
    "The rbs source will crash while handling EndRemoteBootstrapSessionRequestPB i.e. "
    "after successfully serving all data (SSTs & WALs) when the rbs client makes an rpc "
    "to intimate success and request to keep the log anchor alive for its local bootstrap. "
    "Note that this happens when the new peer is in PRE_VOTER state, and hence it gets "
    "tombstoned and re-attemots rbs later.");

DEFINE_test_flag(double, fault_fail_rbs_fetch_data_prob, 0.0,
    "Fraction of the time when the node would fail RemoteBootstrapService::FetchData() RPC call.");

DEFINE_test_flag(bool, local_catalog_ignore_copy_session, false,
    "Serve a local catalog copy session as a plain remote bootstrap session, as a master without "
    "copy session support does.");

DEFINE_test_flag(string, local_catalog_refuse_copy_sessions_uuid, "",
    "The server with this permanent uuid refuses every local catalog copy session.");

DEFINE_test_flag(string, local_catalog_delay_copy_begin_uuid, "",
    "The server with this permanent uuid sleeps for TEST_local_catalog_copy_begin_delay_ms after "
    "it registers a local catalog copy session and before it creates the session's checkpoint.");

DEFINE_test_flag(int32, local_catalog_copy_begin_delay_ms, 0,
    "See TEST_local_catalog_delay_copy_begin_uuid.");

DECLARE_bool(local_catalog_serve_copy_sessions);

METRIC_DEFINE_counter(server, local_catalog_copy_sessions_refused,
    "Local catalog copy sessions refused", yb::MetricUnit::kRequests,
    "Number of remote bootstrap sessions for local catalog copies that this server refused.");
METRIC_DEFINE_counter(server, local_catalog_copy_sessions_refused_for_snapshot,
    "Local catalog copy sessions refused for a snapshot", yb::MetricUnit::kRequests,
    "Number of local catalog copy sessions refused because a snapshot creation waited for the "
    "checkpoint lock.");
METRIC_DEFINE_counter(server, local_catalog_copy_sessions_refused_for_restore,
    "Local catalog copy sessions refused for a restore", yb::MetricUnit::kRequests,
    "Number of local catalog copy sessions refused because a system catalog restore was pending.");

METRIC_DEFINE_gauge_int32(server, num_remote_bootstrap_sessions_serving_data,
    "Number of active Remote Bootstrap Sessions transferring data", yb::MetricUnit::kUnits,
    "Number of Remote Bootstrap Sessions served by this node that are actively transferring data.");
namespace yb {
namespace tserver {

using crc::Crc32c;
using tablet::TabletPeer;

static void SetupErrorAndRespond(rpc::RpcContext* context,
                                 RemoteBootstrapErrorPB::Code code,
                                 const string& message,
                                 const Status& s) {
  LOG(WARNING) << "Error handling RemoteBootstrapService RPC request from "
               << context->requestor_string() << ": "
               << s.ToString();
  RemoteBootstrapErrorPB error;
  StatusToPB(s, error.mutable_status());
  error.set_code(code);
  context->RespondApplicationError(RemoteBootstrapErrorPB::remote_bootstrap_error_ext.number(),
                                   message, error);
}

RemoteBootstrapServiceImpl::RemoteBootstrapServiceImpl(
    FsManager* fs_manager,
    TabletPeerLookupIf* tablet_peer_lookup,
    const scoped_refptr<MetricEntity>& metric_entity,
    CloudInfoPB cloud_info,
    rpc::ProxyCache* proxy_cache,
    std::function<NodeInstancePB()> instance_provider)
    : RemoteBootstrapServiceIf(metric_entity),
      fs_manager_(CHECK_NOTNULL(fs_manager)),
      tablet_peer_lookup_(CHECK_NOTNULL(tablet_peer_lookup)),
      local_cloud_info_pb_(cloud_info),
      proxy_cache_(proxy_cache),
      instance_provider_(std::move(instance_provider)),
      copy_sessions_refused_(
          METRIC_local_catalog_copy_sessions_refused.Instantiate(metric_entity)),
      copy_sessions_refused_for_snapshot_(
          METRIC_local_catalog_copy_sessions_refused_for_snapshot.Instantiate(metric_entity)),
      copy_sessions_refused_for_restore_(
          METRIC_local_catalog_copy_sessions_refused_for_restore.Instantiate(metric_entity)),
      shutdown_latch_(1) {
  CHECK_OK(Thread::Create("remote-bootstrap", "rb-session-exp",
                          &RemoteBootstrapServiceImpl::EndExpiredSessions, this,
                          &session_expiration_thread_));
  num_sessions_serving_data_ = METRIC_num_remote_bootstrap_sessions_serving_data.Instantiate(
      metric_entity, 0);
}

RemoteBootstrapServiceImpl::~RemoteBootstrapServiceImpl() {
}

void RemoteBootstrapServiceImpl::BeginRemoteSnapshotTransferSession(
    const BeginRemoteSnapshotTransferSessionRequestPB* req,
    BeginRemoteSnapshotTransferSessionResponsePB* resp, rpc::RpcContext context) {
  RemoteBootstrapErrorPB::Code error_code;
  auto session_result = CreateRemoteSession(
      req,
      /* tablet_leader_conn_info = */ nullptr, context.requestor_string(), &error_code);

  RPC_RETURN_NOT_OK(session_result, error_code, session_result.status().message().ToString());
  auto session = *session_result;

  RPC_RETURN_NOT_OK(
      session->InitSnapshotTransferSession(), RemoteBootstrapErrorPB::UNKNOWN_ERROR,
      Format(
          "Error initializing remote snapshot transfer session for tablet $0", req->tablet_id()));

  resp->set_session_id(session->session_id());
  resp->set_session_idle_timeout_millis(FLAGS_remote_bootstrap_idle_timeout_ms);
  resp->mutable_superblock()->CopyFrom(session->tablet_superblock());

  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::BeginRemoteBootstrapSession(
        const BeginRemoteBootstrapSessionRequestPB* req,
        BeginRemoteBootstrapSessionResponsePB* resp,
        rpc::RpcContext context) {
  const auto& wait_state = ash::WaitStateInfo::CurrentWaitState();

  if (wait_state) {
    if (req->has_tablet_id()) {
      wait_state->UpdateAuxInfo({
        .tablet_id = req->tablet_id(),
        .method = "BeginRemoteBootstrapSession"});
    }
  }

  RemoteBootstrapErrorPB::Code error_code;
  auto tablet_leader_conn_info =
      req->has_tablet_leader_conn_info() ? &req->tablet_leader_conn_info() : nullptr;
  InitBootstrapSessionOptions init_options;
  init_options.for_local_catalog_copy =
      req->for_local_catalog_copy() && !FLAGS_TEST_local_catalog_ignore_copy_session;
  auto session_result = CreateRemoteSession(
      req, tablet_leader_conn_info, context.requestor_string(), &error_code,
      init_options.for_local_catalog_copy);

  RPC_RETURN_NOT_OK(session_result, error_code, session_result.status().message().ToString());
  auto session = *session_result;

  if (PREDICT_FALSE(!FLAGS_TEST_local_catalog_delay_copy_begin_uuid.empty()) &&
      req->for_local_catalog_copy() &&
      FLAGS_TEST_local_catalog_delay_copy_begin_uuid == fs_manager_->uuid()) {
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_local_catalog_copy_begin_delay_ms));
  }

  init_options.deadline = context.GetClientDeadline();
  auto init_status = session->InitBootstrapSession(init_options);
  if (!init_status.ok() && init_options.for_local_catalog_copy) {
    FailLocalCatalogCopySession(session);
    RPC_RETURN_APP_ERROR(
        session->copy_refusal() != LocalCatalogCopyRefusal::kNone
            ? RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY
            : RemoteBootstrapErrorPB::UNKNOWN_ERROR,
        Format("Error initializing local catalog copy session for tablet $0", req->tablet_id()),
        init_status);
  }
  RPC_RETURN_NOT_OK(
      init_status, RemoteBootstrapErrorPB::UNKNOWN_ERROR,
      Format("Error initializing remote bootstrap session for tablet $0", req->tablet_id()));

  resp->set_session_id(session->session_id());
  resp->set_session_idle_timeout_millis(FLAGS_remote_bootstrap_idle_timeout_ms);
  resp->mutable_superblock()->CopyFrom(session->tablet_superblock());
  resp->mutable_initial_committed_cstate()->CopyFrom(session->initial_committed_cstate());
  resp->set_retryable_requests_file_flushed(session->has_retryable_requests_file());
  if (session->quiescent_marker()) {
    *resp->mutable_quiescent_marker() = *session->quiescent_marker();
  }

  auto const& log_segments = session->log_segments();
  resp->mutable_deprecated_wal_segment_seqnos()->Reserve(narrow_cast<int>(log_segments.size()));
  for (const scoped_refptr<log::ReadableLogSegment>& segment : log_segments) {
    resp->add_deprecated_wal_segment_seqnos(segment->header().sequence_number());
  }
  if (!log_segments.empty()) {
    const log::ReadableLogSegmentPtr& first_segment = CHECK_RESULT(log_segments.front());
    resp->set_first_wal_segment_seqno(first_segment->header().sequence_number());
  }

  if (const auto& checkpoint = session->local_catalog_checkpoint()) {
    checkpoint->intents_op_id.ToPB(resp->mutable_checkpoint_intents_op_id());
    checkpoint->regular_op_id.ToPB(resp->mutable_checkpoint_regular_op_id());
    checkpoint->settle_op_id.ToPB(resp->mutable_settle_op_id());
    for (const auto& id : checkpoint->open_transaction_ids) {
      resp->add_open_transaction_ids(id.data(), id.size());
    }
    if (instance_provider_) {
      *resp->mutable_source_instance() = instance_provider_();
    }
  }

  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::FailLocalCatalogCopySession(
    const scoped_refptr<RemoteBootstrapSession>& session) {
  switch (session->copy_refusal()) {
    case LocalCatalogCopyRefusal::kNone:
      break;
    case LocalCatalogCopyRefusal::kSnapshotWaiting:
      copy_sessions_refused_for_snapshot_->Increment();
      copy_sessions_refused_->Increment();
      break;
    case LocalCatalogCopyRefusal::kRestorePending:
      copy_sessions_refused_for_restore_->Increment();
      copy_sessions_refused_->Increment();
      break;
    case LocalCatalogCopyRefusal::kRefused:
      copy_sessions_refused_->Increment();
      break;
  }
  std::lock_guard l(sessions_mutex_);
  auto it = sessions_.find(session->session_id());
  // A retry from the same requestor may have pruned it already.
  if (it != sessions_.end() && it->second.session == session) {
    if (!session->Succeeded()) {
      num_sessions_serving_data_->Decrement();
      LOG_IF(DFATAL, nsessions_serving_data_.fetch_sub(1, std::memory_order_acq_rel) <= 0)
          << "found nsessions_serving_data_ <= 0 when failing rbs session "
          << session->session_id();
    }
    RemoveRemoteBootstrapSession(session->session_id());
  }
}

void RemoteBootstrapServiceImpl::GetLocalCatalogTransactionState(
    const GetLocalCatalogTransactionStateRequestPB* req,
    GetLocalCatalogTransactionStateResponsePB* resp,
    rpc::RpcContext context) {
  if (!FLAGS_local_catalog_serve_copy_sessions || FLAGS_TEST_local_catalog_ignore_copy_session) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY, "Local catalog copies are not served",
        STATUS(IllegalState, "Local catalog copy sessions are not served"));
  }
  auto tablet_peer = tablet_peer_lookup_->GetServingTablet(req->tablet_id());
  RPC_RETURN_NOT_OK(
      tablet_peer, RemoteBootstrapErrorPB::TABLET_NOT_FOUND,
      Format("Unable to find specified tablet: $0", req->tablet_id()));
  auto tablet = (*tablet_peer)->shared_tablet_maybe_null();
  if (!tablet || !tablet->transaction_participant() ||
      !tablet->transaction_participant()->AllTransactionsLoaded()) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY, "Tablet is not ready",
        STATUS_FORMAT(IllegalState, "Tablet $0 is not ready", req->tablet_id()));
  }
  auto consensus = (*tablet_peer)->GetRaftConsensus();
  RPC_RETURN_NOT_OK(
      consensus, RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY,
      Format("Tablet $0 has no Raft consensus", req->tablet_id()));
  std::vector<TransactionId> ids;
  ids.reserve(req->transaction_ids_size());
  for (const auto& id_bytes : req->transaction_ids()) {
    auto id = FullyDecodeTransactionId(id_bytes);
    RPC_RETURN_NOT_OK(
        id, RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST, "Invalid transaction id");
    ids.push_back(*id);
  }
  // R is read after the open subset, as in a copy session.
  for (const auto& id : tablet->transaction_participant()->GetTransactionsWithoutApplyOpId(&ids)) {
    resp->add_open_transaction_ids(id.data(), id.size());
  }
  (*consensus)->GetLastAppliedOpId().ToPB(resp->mutable_settle_op_id());
  if (instance_provider_) {
    *resp->mutable_source_instance() = instance_provider_();
  }
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::CheckRemoteBootstrapSessionActive(
    const CheckRemoteBootstrapSessionActiveRequestPB* req,
    CheckRemoteBootstrapSessionActiveResponsePB* resp,
    rpc::RpcContext context) {
  // Look up and validate remote bootstrap session.
  std::lock_guard l(sessions_mutex_);
  auto it = sessions_.find(req->session_id());
  if (it != sessions_.end()) {
    if (req->keepalive()) {
      RemoteBootstrapErrorPB::Code app_error;
      WARN_NOT_OK(it->second.ResetExpiration(&app_error),
                  Format("Refresh Log Anchor session failed"));
    }
    resp->set_session_is_active(true);
    context.RespondSuccess();
  } else {
    resp->set_session_is_active(false);
    context.RespondSuccess();
  }
}

void RemoteBootstrapServiceImpl::FetchData(const FetchDataRequestPB* req,
                                           FetchDataResponsePB* resp,
                                           rpc::RpcContext context) {
  if (PREDICT_FALSE(FLAGS_TEST_inject_latency_before_fetch_data_secs)) {
    LOG(INFO) << "Injecting FetchData latency for test";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_inject_latency_before_fetch_data_secs));
  }

  if (PREDICT_FALSE(RandomActWithProbability(FLAGS_TEST_fault_fail_rbs_fetch_data_prob))) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::IO_ERROR, "TEST_fault_fail_rbs_fetch_data_prob",
        STATUS_FORMAT(NetworkError, "TEST_fault_fail_rbs_fetch_data_prob"));
  }

  const string& session_id = req->session_id();

  // Look up and validate remote bootstrap session.
  scoped_refptr<RemoteBootstrapSession> session;
  {
    std::lock_guard l(sessions_mutex_);
    if (closing_) {
      // Report the session as gone so the destination treats this as terminal and aborts its
      // bootstrap, instead of retrying against a source that is shutting down. See issue #32211.
      RPC_RETURN_APP_ERROR(
          RemoteBootstrapErrorPB::NO_SESSION, "Remote bootstrap service is shutting down",
          STATUS(NotFound, "Remote bootstrap service is shutting down"));
    }
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      RPC_RETURN_APP_ERROR(
          RemoteBootstrapErrorPB::NO_SESSION, "No such session",
          STATUS_FORMAT(NotFound, "Fetch data for unknown sessions id: $0", session_id));
    }
    RemoteBootstrapErrorPB::Code app_error;
    RPC_RETURN_NOT_OK(it->second.ResetExpiration(&app_error),
                      app_error,
                      Format("Refresh Log Anchor session failed"));
    session = it->second.session;
  }

  const auto& wait_state = ash::WaitStateInfo::CurrentWaitState();
  if (wait_state) {
    wait_state->UpdateAuxInfo({.tablet_id = session->tablet_id(), .method = "FetchData"});
  }


  session->EnsureRateLimiterIsInitialized();

  MAYBE_FAULT(FLAGS_TEST_fault_crash_on_handle_rb_fetch_data);

  int64_t rate_limit = session->rate_limiter().GetMaxSizeForNextTransmission();
  VLOG(3) << " rate limiter max len: " << rate_limit;
  GetDataPieceInfo info = {
    .offset = req->offset(),
    .client_maxlen = rate_limit == 0 ? req->max_length() : std::min(req->max_length(), rate_limit),
    .data = std::string(),
    .data_size = 0,
    .error_code = RemoteBootstrapErrorPB::UNKNOWN_ERROR,
  };
  const DataIdPB& data_id = req->data_id();
  RPC_RETURN_NOT_OK(ValidateFetchRequestDataId(data_id, &info.error_code, session),
                    info.error_code, "Invalid DataId");

  session->data_read_timer().resume();
  RPC_RETURN_NOT_OK(session->GetDataPiece(data_id, &info),
                    info.error_code, "Unable to get piece of data file");
  session->data_read_timer().stop();

  {
    SCOPED_WAIT_STATUS(RemoteBootstrap_RateLimiter);
    session->rate_limiter().UpdateDataSizeAndMaybeSleep(info.data.size());
  }

  session->crc_compute_timer().resume();
  uint32_t crc32 = Crc32c(info.data.data(), info.data.length());
  session->crc_compute_timer().stop();

  DataChunkPB* data_chunk = resp->mutable_chunk();
  *data_chunk->mutable_data() = std::move(info.data);
  data_chunk->set_total_data_length(info.data_size);
  data_chunk->set_offset(info.offset);

  // Calculate checksum.
  data_chunk->set_crc32(crc32);
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::EndRemoteBootstrapSession(
        const EndRemoteBootstrapSessionRequestPB* req,
        EndRemoteBootstrapSessionResponsePB* resp,
        rpc::RpcContext context) {
  if (req->has_requestor_uuid() && req->has_tablet_id()) {
    size_t num_ended = 0;
    {
      std::lock_guard l(sessions_mutex_);
      if (!sessions_.contains(req->session_id())) {
        num_ended = PruneStaleRemoteBootstrapSessionsUnlocked(
            req->tablet_id(), req->requestor_uuid(), /* new_session_id= */ std::string());
      }
    }
    if (num_ended != 0) {
      LOG(INFO) << "Ended " << num_ended << " remote bootstrap sessions on tablet "
                << req->tablet_id() << " of peer " << req->requestor_uuid() << " at request of "
                << context.requestor_string();
      context.RespondSuccess();
      return;
    }
  }
  {
    std::lock_guard l(sessions_mutex_);
    RemoteBootstrapErrorPB::Code app_error;
    RPC_RETURN_NOT_OK(DoEndRemoteBootstrapSession(
                          req->session_id(), req->is_success(), &app_error),
                      app_error, "No such session");
    LOG(INFO) << "Request end of remote bootstrap session " << req->session_id()
              << " received from " << context.requestor_string();

    if (!req->keep_session()) {
      RemoveRemoteBootstrapSession(req->session_id());
    } else {
      resp->set_session_kept(true);
    }
  }
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::RemoveRemoteBootstrapSession(
    const RemoveRemoteBootstrapSessionRequestPB* req,
    RemoveRemoteBootstrapSessionResponsePB* resp,
    rpc::RpcContext context) {
  {
    std::lock_guard l(sessions_mutex_);
    RemoveRemoteBootstrapSession(req->session_id());
  }
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::RemoveRemoteBootstrapSession(const std::string& session_id) {
  // Remove the session from the map.
  // It will get destroyed once there are no outstanding refs.
  auto it = sessions_.find(session_id);
  if (it == sessions_.end()) {
    LOG(WARNING) << "Attempt to remove session with unknown id: " << session_id;
    return;
  }
  LOG(INFO) << "Removing remote bootstrap session " << session_id << " on tablet " << session_id
            << " with peer " << it->second.session->requestor_uuid();
  sessions_.erase(it);
}

void RemoteBootstrapServiceImpl::StartShutdown() {
  // Mark the service as closing and tear down active sessions so that in-flight FetchData calls
  // from peers fail fast with NO_SESSION (a terminal error for the destination) instead of them
  // retrying against a source whose tablets are being shut down. Idempotent: a second call after
  // closing_ is set is a no-op. See issue #32211.
  {
    std::lock_guard lock(sessions_mutex_);
    if (std::exchange(closing_, true)) {
      return;
    }
    // Destroy all remote bootstrap sessions.
    std::vector<string> session_ids;
    session_ids.reserve(sessions_.size());
    for (const auto& entry : sessions_) {
      session_ids.push_back(entry.first);
    }
    for (const string& session_id : session_ids) {
      LOG(INFO) << "Destroying remote bootstrap session " << session_id
                << " due to service shutdown";
      RemoteBootstrapErrorPB::Code app_error;
      WARN_NOT_OK(
          DoEndRemoteBootstrapSession(session_id, false, &app_error),
          "DoEndRemoteBootstrapSession failed with status: ");
      RemoveRemoteBootstrapSession(session_id);
    }
  }
  shutdown_latch_.CountDown();
}

void RemoteBootstrapServiceImpl::Shutdown() {
  StartShutdown();
  session_expiration_thread_->Join();

  {
    std::lock_guard l(log_anchors_mutex_);
    std::vector<string> session_ids;
    session_ids.reserve(log_anchors_map_.size());
    for (const auto& entry : log_anchors_map_) {
      session_ids.push_back(entry.first);
    }

    for (const string& session_id : session_ids) {
      LOG(INFO) << "Destroying Remote Bootstrap Log Anchor session " << session_id
                << " due to service shutdown";
      RemoteBootstrapErrorPB::Code app_error;
      WARN_NOT_OK(
          DoEndLogAnchorSession(session_id, &app_error),
          "DoEndLogAnchorSession failed with status: ");
    }
  }
}

template <typename Request>
Result<scoped_refptr<RemoteBootstrapSession>> RemoteBootstrapServiceImpl::CreateRemoteSession(
    const Request* req, const ServerRegistrationPB* tablet_leader_conn_info,
    const std::string& requestor_string, RemoteBootstrapErrorPB::Code* error_code,
    bool for_local_catalog_copy) {
  const string& requestor_uuid = req->requestor_uuid();
  const TabletId& tablet_id = req->tablet_id();

  // For now, we use the requestor_uuid with the tablet id as the session id,
  // but there is no guarantee this will not change in the future.
  MonoTime now = MonoTime::Now();
  const string session_id = Format("$0-$1-$2", requestor_uuid, tablet_id, now.ToString());

  scoped_refptr<RemoteBootstrapAnchorClient> rbs_anchor_client(nullptr);
  if (tablet_leader_conn_info != nullptr) {
    rbs_anchor_client.reset(new RemoteBootstrapAnchorClient(
        requestor_uuid, session_id, proxy_cache_,
        HostPortFromPB(DesiredHostPort(
            tablet_leader_conn_info->broadcast_addresses(),
            tablet_leader_conn_info->private_rpc_addresses(), tablet_leader_conn_info->cloud_info(),
            local_cloud_info_pb_))));
  }

  auto tablet_peer_result = tablet_peer_lookup_->GetServingTablet(tablet_id);
  if (!tablet_peer_result.ok()) {
    *error_code = RemoteBootstrapErrorPB::TABLET_NOT_FOUND;
    return STATUS(NotFound, Format("Unable to find specified tablet: $0", tablet_id));
  }
  auto tablet_peer = std::move(*tablet_peer_result);
  auto s = tablet_peer->CheckRunning();
  if (!s.ok()) {
    *error_code = RemoteBootstrapErrorPB::TABLET_NOT_FOUND;
    return STATUS(NotFound, Format("Tablet is not running yet: $0", tablet_id));
  }
  auto raft_consensus = tablet_peer->GetRaftConsensus();
  if (!raft_consensus.ok()) {
    *error_code = RemoteBootstrapErrorPB::TABLET_NOT_FOUND;
    return STATUS_FORMAT(
        NotFound, "Can't get tablet $0 Raft consensus: $1", tablet_id, raft_consensus.status());
  }
  // The readiness check below waits for a sys catalog restore or a snapshot creation that is being
  // applied, so a copy session is refused before it.
  if (for_local_catalog_copy) {
    if (PREDICT_FALSE(!FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid.empty()) &&
        FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid == fs_manager_->uuid()) {
      copy_sessions_refused_->Increment();
      *error_code = RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY;
      return STATUS(IllegalState, "Flag TEST_local_catalog_refuse_copy_sessions_uuid set");
    }
    auto tablet = tablet_peer->shared_tablet_maybe_null();
    if (tablet && tablet->snapshots().SnapshotCreationWaiting()) {
      copy_sessions_refused_for_snapshot_->Increment();
      copy_sessions_refused_->Increment();
      *error_code = RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY;
      return STATUS_FORMAT(
          IllegalState, "A snapshot creation is waiting on tablet $0", tablet_id);
    }
    if (tablet && tablet->snapshots().RestoreSysCatalogPending()) {
      copy_sessions_refused_for_restore_->Increment();
      copy_sessions_refused_->Increment();
      *error_code = RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY;
      return STATUS_FORMAT(
          IllegalState, "A system catalog restore is pending on tablet $0", tablet_id);
    }
  }
  s = raft_consensus.get()->CheckReadyAsRbsSource();
  if (!s.ok()) {
    *error_code = RemoteBootstrapErrorPB::NOT_READY_AS_RBS_SOURCE;
    return STATUS_FORMAT(TryAgain, "Tablet $0 is not ready as RBS source: $1", tablet_id, s);
  }

  scoped_refptr<RemoteBootstrapSession> session;
  {
    std::lock_guard l(sessions_mutex_);
    if (closing_) {
      // Report the session as gone so the destination treats this as terminal and aborts its
      // bootstrap, instead of retrying against a source that is shutting down. See issue #32211.
      // A copy has no bootstrap to abort and tries another master.
      *error_code = for_local_catalog_copy ? RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY
                                           : RemoteBootstrapErrorPB::NO_SESSION;
      return STATUS(ShutdownInProgress, "Remote bootstrap service is shutting down");
    }
    // Evict any prior session for the same (requestor, tablet) that the destination did not
    // tear down cleanly. The new session is guaranteed not to be in sessions_ yet (the suffix
    // is MonoTime::Now() captured a few lines above), so the prune never touches it.
    PruneStaleRemoteBootstrapSessionsUnlocked(tablet_id, requestor_uuid, session_id);
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      LOG(INFO) << "Beginning new remote bootstrap session on tablet " << tablet_id << " from peer "
                << requestor_uuid << " at " << requestor_string << ": session id = " << session_id;
      session.reset(new RemoteBootstrapSession(
          tablet_peer, session_id, requestor_uuid, &nsessions_serving_data_, rbs_anchor_client));
      it = sessions_.emplace(session_id, SessionData{session, CoarseTimePoint()}).first;
      num_sessions_serving_data_->Increment();
      nsessions_serving_data_.fetch_add(1, std::memory_order_acq_rel);
    } else {
      session = it->second.session;
      LOG(INFO) << "Re-initializing existing remote bootstrap session on tablet " << tablet_id
                << " from peer " << requestor_uuid << " at " << requestor_string
                << ": session id = " << session_id;
      // Since the session id is of the <dest peer id><tablet peer id><now>, re-use of a session
      // should be rare. Hence, ignore updating nsessions_serving_data_ in this case.
    }

    s = it->second.ResetExpiration(error_code);
    if (!s.ok()) {
      return STATUS(RuntimeError, "Refresh Log Anchor session failed");
    }
  }

  // Leader-side log_anchors_map_ prune for S != L -> S == L retry (see .h).
  {
    std::lock_guard l(log_anchors_mutex_);
    PruneStaleRemoteLogAnchorsForNewSessionUnlocked(tablet_id, requestor_uuid, session_id);
  }

  return session;
}

Status RemoteBootstrapServiceImpl::ValidateFetchRequestDataId(
        const DataIdPB& data_id,
        RemoteBootstrapErrorPB::Code* app_error,
        const scoped_refptr<RemoteBootstrapSession>& session) const {
  int num_set = (data_id.type() == DataIdPB::RETRYABLE_REQUESTS)
      + data_id.has_wal_segment_seqno() + data_id.has_file_name();
  if (PREDICT_FALSE(num_set != 1)) {
    *app_error = RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST;
    return STATUS(InvalidArgument,
        Format("Only one of segment sequence number, and file name can be specified. "
               "DataTypeID: $0", data_id.ShortDebugString()));
  }

  return session->ValidateDataId(data_id);
}

Status RemoteBootstrapServiceImpl::SessionData::ResetExpiration(
    RemoteBootstrapErrorPB::Code* app_error) {
  auto timeout_delta = session->Succeeded()
      ? FLAGS_remote_bootstrap_successful_session_idle_timeout_ms * 1ms
      : FLAGS_remote_bootstrap_idle_timeout_ms * 1ms;
  expiration = CoarseMonoClock::now() + timeout_delta;
  auto status = session->RefreshRemoteLogAnchorSessionAsync();
  if (!status.ok()) {
    *app_error = RemoteBootstrapErrorPB::REMOTE_LOG_ANCHOR_FAILURE;
  }
  return status;
}

Status RemoteBootstrapServiceImpl::DoEndRemoteBootstrapSession(
        const std::string& session_id,
        bool session_succeeded,
        RemoteBootstrapErrorPB::Code* app_error) {
  auto it = sessions_.find(session_id);
  if (it == sessions_.end()) {
    *app_error = RemoteBootstrapErrorPB::NO_SESSION;
    return STATUS_FORMAT(NotFound, "End of unknown session id: $0", session_id);
  }
  auto session = it->second.session;

  // The function is called in two paths -
  // 1. After the rbs destination completes the fetch data phase
  // 2. When this node is removing the rbs session source since it expired.
  //
  // nsessions_serving_data_ is updated exactly once either as part of 1 or 2. This holds true
  // even when expiring a session that completed the fetch data phase.
  if (session_succeeded || session->Succeeded()) {
    if(!session->Succeeded()) {
      session->SetSuccess();
      num_sessions_serving_data_->Decrement();
      LOG_IF(DFATAL, nsessions_serving_data_.fetch_sub(1, std::memory_order_acq_rel) <= 0)
          << "found nsessions_serving_data_ <= 0 when updating rbs session " << session_id;

      const auto total_bytes = session->rate_limiter().total_bytes();
      LOG(INFO) << std::fixed << std::setprecision(3) << "Remote bootstrap session with id "
        << session_id << " completed. Stats: Transmission rate: "
        << session->rate_limiter().GetRate() << ", RateLimiter total time slept: "
        << session->rate_limiter().total_time_slept() << ", Total bytes: "
        << total_bytes << ", Read rate "
        << (total_bytes / session->data_read_timer().elapsed().wall_millis())
        << " bytes/msec (Total ms: " << session->data_read_timer().elapsed().wall_millis()
        << "), CRC computation rate: "
        << (total_bytes / session->crc_compute_timer().elapsed().wall_millis()) << " bytes/msec"
        << "(Total ms: " << session->crc_compute_timer().elapsed().wall_millis() << ")";
    }

    AtomicFlagSleepMs(&FLAGS_TEST_delay_end_rbs_session_ms);
    MAYBE_FAULT(FLAGS_TEST_fault_crash_leader_while_handling_end_rbs_request);
    RemoteBootstrapErrorPB::Code app_error;
    return it->second.ResetExpiration(&app_error);
  } else {
    num_sessions_serving_data_->Decrement();
    LOG_IF(DFATAL, nsessions_serving_data_.fetch_sub(1, std::memory_order_acq_rel) <= 0)
          << "found nsessions_serving_data_ <= 0 when updating rbs session " << session_id;
    LOG(WARNING)
        << "Remote bootstrap session " << session_id << " on tablet " << session->tablet_id()
        << " with peer " << session->requestor_uuid() << " failed. session_succeeded = "
        << session_succeeded;
  }

  return Status::OK();
}

RemoteBootstrapServiceImpl::LogAnchorSessionData::LogAnchorSessionData(
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
    const std::shared_ptr<log::LogAnchor>& log_anchor_ptr)
    : tablet_peer_(tablet_peer), log_anchor_ptr_(log_anchor_ptr) {}

RemoteBootstrapServiceImpl::LogAnchorSessionData::~LogAnchorSessionData() {}

void RemoteBootstrapServiceImpl::LogAnchorSessionData::ResetExpiration(bool session_succeeded) {
  // The timeout period for remote bootstrap anchor session should be >> remote bootstrap session
  // as we need to account for the additional latency for communication between the source serving
  // the rbs requests and the tablet leader peer.
  auto timeout_delta = session_succeeded
      ? FLAGS_remote_bootstrap_successful_session_idle_timeout_ms * 1ms
      : FLAGS_remote_bootstrap_idle_timeout_ms * 1ms;
  expiration_ = CoarseMonoClock::now() + timeout_delta + 5s;
}

void RemoteBootstrapServiceImpl::RegisterLogAnchor(
    const RegisterLogAnchorRequestPB* req,
    RegisterLogAnchorResponsePB* resp,
    rpc::RpcContext context) {
  VLOG_WITH_FUNC(4) << req->ShortDebugString();

  auto tablet_peer_result = tablet_peer_lookup_->GetServingTablet(req->tablet_id());
  RPC_RETURN_NOT_OK(
      tablet_peer_result,
      RemoteBootstrapErrorPB::TABLET_NOT_FOUND,
      Format("Unable to find specified tablet: $0", req->tablet_id()));
  auto tablet_peer = std::move(*tablet_peer_result);
  RPC_RETURN_NOT_OK(
      tablet_peer->CheckRunning(),
      RemoteBootstrapErrorPB::TABLET_NOT_FOUND,
      Format("Tablet is not running yet: $0", req->tablet_id()));

  const auto requested_log_index = req->op_id().index();
  auto min_anchorable_index = tablet_peer->log()->MinAnchorableIndex();
  RPC_RETURN_NOT_OK(
      min_anchorable_index,
      RemoteBootstrapErrorPB::TABLET_NOT_FOUND,
      Format("LogReader not available for tablet: $0", req->tablet_id()));

  if (requested_log_index < *min_anchorable_index) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::REMOTE_LOG_ANCHOR_FAILURE,
        Format("Cannot register LogAnchor"),
        STATUS_FORMAT(NotFound, "Requested LogAnchor index($0) < min_anchorable_index($1)",
                      requested_log_index, *min_anchorable_index));
  }

  MAYBE_FAULT(FLAGS_TEST_fault_crash_on_rbs_anchor_register);

  {
    std::lock_guard l(log_anchors_mutex_);
    auto it = log_anchors_map_.find(req->owner_info());
    if (it == log_anchors_map_.end()) {
      std::shared_ptr<log::LogAnchor> log_anchor_ptr(new log::LogAnchor());
      tablet_peer->log_anchor_registry()->Register(
          requested_log_index, req->owner_info(), log_anchor_ptr.get());
      std::shared_ptr<LogAnchorSessionData> anchor_session_data(
          new LogAnchorSessionData(tablet_peer, log_anchor_ptr));
      it = log_anchors_map_.emplace(req->owner_info(), anchor_session_data).first;
      LOG(INFO) << "Beginning new remote log anchor session on tablet " << req->tablet_id()
                << " with session id = " << req->owner_info();
    } else {
      tablet_peer = it->second->tablet_peer_;
      std::shared_ptr<log::LogAnchor> log_anchor_ptr(it->second->log_anchor_ptr_);
      RPC_RETURN_NOT_OK(
          tablet_peer->log_anchor_registry()->UpdateRegistration(
              requested_log_index, log_anchor_ptr.get()),
          RemoteBootstrapErrorPB::REMOTE_LOG_ANCHOR_FAILURE,
          Format(
              "Cannot Update LogAnchor for tablet $0 to index $1", tablet_peer->tablet_id(),
              requested_log_index));
      LOG(INFO) << "Re-initializing existing remote log anchor session on tablet "
                << req->tablet_id() << " with session id = " << req->owner_info();
    }
    it->second->ResetExpiration(req->session_succeeded());
  }

  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::UpdateLogAnchor(
    const UpdateLogAnchorRequestPB* req, UpdateLogAnchorResponsePB* resp, rpc::RpcContext context) {
  std::lock_guard l(log_anchors_mutex_);
  auto it = log_anchors_map_.find(req->owner_info());
  if (it == log_anchors_map_.end()) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::NO_SESSION,
        Format("Log Anchor session not found."),
        STATUS_FORMAT(IllegalState, "Couldn't find Log Anchor session: $0", req->owner_info()));
  }

  const auto requested_log_index = req->op_id().index();
  std::shared_ptr<tablet::TabletPeer> tablet_peer(it->second->tablet_peer_);
  std::shared_ptr<log::LogAnchor> log_anchor_ptr(it->second->log_anchor_ptr_);
  it->second->ResetExpiration(req->session_succeeded());
  RPC_RETURN_NOT_OK(
      tablet_peer->log_anchor_registry()->UpdateRegistration(
          requested_log_index, log_anchor_ptr.get()),
      RemoteBootstrapErrorPB::REMOTE_LOG_ANCHOR_FAILURE,
      Format(
          "Cannot Update LogAnchor for tablet $0 to $1", tablet_peer->tablet_id(),
          requested_log_index));

  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::KeepLogAnchorAlive(
    const KeepLogAnchorAliveRequestPB* req,
    KeepLogAnchorAliveResponsePB* resp,
    rpc::RpcContext context) {
  std::lock_guard l(log_anchors_mutex_);
  auto it = log_anchors_map_.find(req->owner_info());
  if (it == log_anchors_map_.end()) {
    RPC_RETURN_APP_ERROR(
        RemoteBootstrapErrorPB::NO_SESSION,
        Format("Log Anchor session not found."),
        STATUS_FORMAT(IllegalState, "Couldn't find Log Anchor session: $0", req->owner_info()));
  }
  std::shared_ptr<tablet::TabletPeer> tablet_peer(it->second->tablet_peer_);
  std::shared_ptr<log::LogAnchor> log_anchor_ptr(it->second->log_anchor_ptr_);
  it->second->ResetExpiration(req->session_succeeded());
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::UnregisterLogAnchor(
    const UnregisterLogAnchorRequestPB* req,
    UnregisterLogAnchorResponsePB* resp,
    rpc::RpcContext context) {
  VLOG_WITH_FUNC(4) << req->ShortDebugString();

  RemoteBootstrapErrorPB::Code app_error;
  std::lock_guard l(log_anchors_mutex_);
  RPC_RETURN_NOT_OK(
      DoEndLogAnchorSession(req->owner_info(), &app_error),
      app_error,
      Format("No existing Log Anchor session with id $0", req->owner_info())
  );
  LOG(INFO) << "Request end of remote log anchor session " << req->owner_info();
  RemoveLogAnchorSession(req->owner_info());
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::ChangePeerRole(
    const ChangePeerRoleRequestPB* req, ChangePeerRoleResponsePB* resp, rpc::RpcContext context) {
  // Promotion of the new peer from PRE_VOTER to VOTER is deferred to the leader and is no more
  // done on the RBS path. The behavior was introduced in https://phorge.dev.yugabyte.com/D50025.
  LOG_WITH_FUNC(WARNING) << "method deprecated.";

  std::shared_ptr<tablet::TabletPeer> tablet_peer;
  {
    std::lock_guard l(log_anchors_mutex_);
    auto it = log_anchors_map_.find(req->owner_info());
    if (it == log_anchors_map_.end()) {
      RPC_RETURN_APP_ERROR(
          RemoteBootstrapErrorPB::NO_SESSION,
          Format("Log Anchor session not found."),
          STATUS_FORMAT(IllegalState, "Couldn't find Log Anchor session: $0", req->owner_info()));
    }

    tablet_peer = it->second->tablet_peer_;
    it->second->ResetExpiration(true /* ChangeRole is only called for successful rbs sessions */);
  }

  // The leader would promote the new PRE_VOTER peer to VOTER on realizing it on
  // heartbeats/consensus requests anyways. There's no need for us to do it here.
  context.RespondSuccess();
}

void RemoteBootstrapServiceImpl::RemoveLogAnchorSession(const std::string& session_id) {
  auto it = log_anchors_map_.find(session_id);
  if (it == log_anchors_map_.end()) {
    LOG(WARNING) << "Attempt to remove Log Anchor session with unknown id: " << session_id;
    return;
  }
  log_anchors_map_.erase(it);
}

Status RemoteBootstrapServiceImpl::DoEndLogAnchorSession(
    const std::string& session_id, RemoteBootstrapErrorPB::Code* app_error) {
  auto it = log_anchors_map_.find(session_id);
  if (it == log_anchors_map_.end()) {
    *app_error = RemoteBootstrapErrorPB::NO_SESSION;
    return STATUS_FORMAT(NotFound, "End of unknown Log Anchor session id: $0", session_id);
  }

  std::shared_ptr<tablet::TabletPeer> tablet_peer(it->second->tablet_peer_);
  std::shared_ptr<log::LogAnchor> log_anchor_ptr(it->second->log_anchor_ptr_);
  auto s = tablet_peer->log_anchor_registry()->UnregisterIfAnchored(log_anchor_ptr.get());
  if (!s.ok()) {
    *app_error = RemoteBootstrapErrorPB::REMOTE_LOG_ANCHOR_FAILURE;
    return STATUS_FORMAT(NotFound, "Couldn't unregister LogAnchor for session: $0", session_id);
  }

  return Status::OK();
}

void RemoteBootstrapServiceImpl::PruneStaleRemoteLogAnchorsForNewSessionUnlocked(
    const std::string& tablet_id, const std::string& requestor_uuid,
    const std::string& new_session_id) {
  // RemoteBootstrapAnchorClient registers anchors on the leader with owner_info equal to the
  // source-side session_id, formatted as "<requestor_uuid>-<tablet_id>-<MonoTime::ToString>".
  const std::string stable_prefix = Format("$0-$1-", requestor_uuid, tablet_id);
  std::vector<string> stale_owner_infos;
  stale_owner_infos.reserve(log_anchors_map_.size());
  for (const auto& [owner_info, session_data] : log_anchors_map_) {
    if (owner_info.compare(0, stable_prefix.size(), stable_prefix) != 0) {
      continue;
    }
    if (session_data->tablet_peer_->tablet_id() != tablet_id) {
      continue;
    }
    stale_owner_infos.push_back(owner_info);
  }

  for (const auto& owner_info : stale_owner_infos) {
    VLOG(1) << "Pruning stale remote log anchor session " << owner_info
            << " before new bootstrap session " << new_session_id
            << " for tablet " << tablet_id;
    RemoteBootstrapErrorPB::Code app_error = RemoteBootstrapErrorPB::UNKNOWN_ERROR;
    WARN_NOT_OK(
        DoEndLogAnchorSession(owner_info, &app_error),
        Format("Pruning stale log anchor session $0 failed", owner_info));
    RemoveLogAnchorSession(owner_info);
  }
}

size_t RemoteBootstrapServiceImpl::PruneStaleRemoteBootstrapSessionsUnlocked(
    const std::string& tablet_id, const std::string& requestor_uuid,
    const std::string& new_session_id) {
  std::vector<std::string> stale_session_ids;
  stale_session_ids.reserve(sessions_.size());
  for (const auto& [session_id, session_data] : sessions_) {
    if (session_id == new_session_id) {
      continue;
    }
    const auto& prior_session = session_data.session;
    if (prior_session->requestor_uuid() != requestor_uuid) {
      continue;
    }
    if (prior_session->tablet_id() != tablet_id) {
      continue;
    }
    stale_session_ids.push_back(session_id);
  }

  for (const auto& session_id : stale_session_ids) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      continue;
    }
    // Inline minimal eviction (avoid DoEndRemoteBootstrapSession / mutex_); see
    // https://github.com/yugabyte/yugabyte-db/issues/31848 for lifecycle refactor.
    const auto& prior_session = it->second.session;
    const bool prior_already_decremented = prior_session->Succeeded();
    VLOG(1) << "Pruning stale remote bootstrap session " << session_id
            << " on tablet " << tablet_id << " from peer " << requestor_uuid
            << " before starting new session " << new_session_id
            << ", succeeded=" << prior_already_decremented;
    if (!prior_already_decremented) {
      num_sessions_serving_data_->Decrement();
      LOG_IF(DFATAL, nsessions_serving_data_.fetch_sub(1) <= 0)
          << "found nsessions_serving_data_ <= 0 when pruning rbs session " << session_id;
    }
    sessions_.erase(it);
  }
  return stale_session_ids.size();
}

void RemoteBootstrapServiceImpl::EndExpiredRemoteBootstrapSessions() {
  std::lock_guard l(sessions_mutex_);
  if (closing_) {
    return;
  }
  auto now = CoarseMonoClock::Now();

  std::vector<string> expired_session_ids;
  for (const auto& entry : sessions_) {
    if (entry.second.expiration < now) {
      expired_session_ids.push_back(entry.first);
    }
  }
  for (const string& session_id : expired_session_ids) {
    LOG(INFO) << "Remote bootstrap session " << session_id << " has expired. Terminating session.";
    RemoteBootstrapErrorPB::Code app_error;
    WARN_NOT_OK(
        DoEndRemoteBootstrapSession(session_id, false, &app_error),
        "DoEndRemoteBootstrapSession failed with status: ");
    RemoveRemoteBootstrapSession(session_id);
  }
}

void RemoteBootstrapServiceImpl::EndExpiredLogAnchorSessions() {
  std::lock_guard l(log_anchors_mutex_);
  auto now = CoarseMonoClock::Now();

  std::vector<string> expired_session_ids;
  for (const auto& entry : log_anchors_map_) {
    if (entry.second->expiration_ < now) {
      expired_session_ids.push_back(entry.first);
    }
  }
  for (const string& session_id : expired_session_ids) {
    LOG(INFO) << "Remote Bootstrap Log Anchor session " << session_id
              << " has expired. Terminating session.";
    RemoteBootstrapErrorPB::Code app_error;
    WARN_NOT_OK(
        DoEndLogAnchorSession(session_id, &app_error),
        "DoEndLogAnchorSession failed with status: ");
    RemoveLogAnchorSession(session_id);
  }
}

void RemoteBootstrapServiceImpl::EndExpiredSessions() {
  do {
    EndExpiredRemoteBootstrapSessions();
    EndExpiredLogAnchorSessions();
  } while (!shutdown_latch_.WaitFor(MonoDelta::FromMilliseconds(
                                    FLAGS_remote_bootstrap_timeout_poll_period_ms)));
}

void RemoteBootstrapServiceImpl::DumpStatusHtml(std::ostream& out) {
  out << "<h1>Remote Bootstrap Sessions</h1>" << std::endl;
  out << "<table class='table table-striped'>" << std::endl;
  out << "<tr><th> Tablet ID </th><th> Peer ID </th><th> Time to expire </th></tr>" << std::endl;
  auto now = CoarseMonoClock::Now();
  {
    std::lock_guard l(sessions_mutex_);
    for (const auto& [_, session_data] : sessions_) {
      auto& session = session_data.session;
      out << "<tr>"
            << "<td>" << session->tablet_id() << "</td>"
            << "<td>" << session->requestor_uuid() << "</td>"
            << "<td>" << ToStringRelativeToNowOnly(session_data.expiration, now) << "</td>"
          << "</tr>";
    }
  }
  out << "</table>" << std::endl;

  out << "<h1>Remote Log Anchor Sessions</h1>" << std::endl;
  out << "<table class='table table-striped'>" << std::endl;
  out << "<tr>"
        << "<th> Owner Info [requestor_uuid-tablet_id-start_timestamp] </th>"
        << "<th> Anchored at Log Index </th>"
        << "<th> Time to expire </th>"
      << "</tr>" << std::endl;
  {
    std::lock_guard l(log_anchors_mutex_);
    for (const auto& [id, session_data] : log_anchors_map_) {
      auto& log_anchor = session_data->log_anchor_ptr_;
      out << "<tr>"
            << "<td>" << id << "</td>"
            << "<td>" << log_anchor->index() << "</td>"
            << "<td>" << ToStringRelativeToNowOnly(session_data->expiration_, now) << "</td>"
          << "</tr>";
    }
  }
  out << "</table>" << std::endl;
}

} // namespace tserver
} // namespace yb
