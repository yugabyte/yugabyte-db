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

#pragma once

#include <functional>

#include "yb/cdc/cdc_service.pb.h"

#include "yb/common/common.fwd.h"
#include "yb/common/wire_protocol.h"
#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_error.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/master/master_heartbeat.fwd.h"
#include "yb/rpc/rpc_context.h"
#include "yb/server/clock.h"

#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/tablet_peer_lookup.h"
#include "yb/tablet/tablet_error.h"
#include "yb/tserver/tablet_server_interface.h"
#include "yb/tserver/tserver_error.h"

#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/status_callback.h"
#include "yb/util/status_format.h"

DECLARE_bool(TEST_hide_details_for_pg_regress);

namespace yb::tserver {

// Non-template helpers.

void SetupErrorAndRespond(TabletServerErrorPB* error,
                          const Status& s,
                          TabletServerErrorPB::Code code,
                          rpc::RpcContext* context);

void SetupErrorAndRespond(TabletServerErrorPB* error,
                          const Status& s,
                          rpc::RpcContext* context);

void SetupErrorAndRespond(LWTabletServerErrorPB* error,
                          const Status& s,
                          TabletServerErrorPB::Code code,
                          rpc::RpcContext* context);

void SetupErrorAndRespond(LWTabletServerErrorPB* error,
                          const Status& s,
                          rpc::RpcContext* context);

Result<int64_t> LeaderTerm(const tablet::TabletPeer& tablet_peer);

// Same as above, for tablet_peer's consensus already fetched by the caller.
Result<int64_t> LeaderTerm(
    const tablet::TabletPeer& tablet_peer, const consensus::Consensus& consensus);

std::string CatalogInvalMessagesDataDebugString(const master::TSHeartbeatResponsePB& resp);
std::string CatalogInvalMessagesDataDebugString(
    const tserver::DBCatalogInvalMessagesDataPB& db_catalog_inval_messages_data);

// Template helpers.

template<class ReqClass>
Result<bool> CheckUuidMatch(TabletPeerLookupIf* tablet_manager,
                            const char* method_name,
                            const ReqClass* req,
                            const std::string& requestor_string) {
  const std::string& local_uuid = tablet_manager->NodeInstance().permanent_uuid();
  if (req->dest_uuid().empty()) {
    // Maintain compat in release mode, but complain.
    std::string msg = Format("$0: Missing destination UUID in request from $1: $2",
        method_name, requestor_string, req->ShortDebugString());
    YB_LOG_EVERY_N(DFATAL, 100) << msg;
    return true;
  }
  if (PREDICT_FALSE(req->dest_uuid() != local_uuid)) {
    const Status s = STATUS_FORMAT(InvalidArgument,
        "$0: Wrong destination UUID requested. Local UUID: $1. Requested UUID: $2",
        method_name, local_uuid, req->dest_uuid());
    LOG(WARNING) << s.ToString() << ": from " << requestor_string
                 << ": " << req->ShortDebugString();
    return s.CloneAndAddErrorCode(TabletServerError(TabletServerErrorPB::WRONG_SERVER_UUID));
  }
  return true;
}

template<class ReqClass, class RespClass>
bool CheckUuidMatchOrRespond(TabletPeerLookupIf* tablet_manager,
                             const char* method_name,
                             const ReqClass* req,
                             RespClass* resp,
                             rpc::RpcContext* context) {
  Result<bool> result = CheckUuidMatch(tablet_manager, method_name,
                                       req, context->requestor_string());
  if (!result.ok()) {
     SetupErrorAndRespond(resp->mutable_error(), result.status(), context);
     return false;
  }
  return result.get();
}

template <class RespType>
void HandleErrorResponse(
    RespType* resp, rpc::RpcContext* context, const Status& s,
    const std::optional<TabletServerErrorPB::Code>& error_code = std::nullopt) {
  resp->Clear();
  SetupErrorAndRespond(
      resp->mutable_error(), s, error_code.value_or(TabletServerErrorPB::UNKNOWN_ERROR), context);
}

template <class RespType>
void HandleResponse(
    RespType* resp, const std::shared_ptr<rpc::RpcContext>& context, const Status& s) {
  if (PREDICT_FALSE(!s.ok())) {
    HandleErrorResponse(resp, context.get(), s);
    return;
  }
  context->RespondSuccess();
}

template <class RespType>
StdStatusCallback BindHandleResponse(RespType* resp,
                                  const std::shared_ptr<rpc::RpcContext>& context) {
  return std::bind(&HandleResponse<RespType>, resp, context, std::placeholders::_1);
}

struct TabletPeerTablet {
  std::shared_ptr<tablet::TabletPeer> tablet_peer;
  tablet::TabletPtr tablet;
};

// Lookup the given tablet, ensuring that it both exists and is RUNNING.
// If it is not, respond to the RPC associated with 'context' after setting
// resp->mutable_error() to indicate the failure reason.
//
// Returns true if successful.
Result<TabletPeerTablet> LookupTabletPeer(
    TabletPeerLookupIf* tablet_manager,
    TabletIdView tablet_id);

bool IsErrorCodeNotTheLeader(const Status& status);

template<class RespClass, class Key>
Result<TabletPeerTablet> LookupTabletPeerOrRespond(
    TabletPeerLookupIf* tablet_manager,
    const Key& tablet_id,
    RespClass* resp,
    rpc::RpcContext* context) {
  Result<TabletPeerTablet> result = LookupTabletPeer(tablet_manager, tablet_id);
  if (!result.ok()) {
    SetupErrorAndRespond(resp->mutable_error(), result.status(), context);
    return result.status();
  }
  return result.get();
}

template <class Response>
concept HasSetPropagatedHybridTimeField =
    requires(Response response) { response.propagated_hybrid_time(); };

template <class Response>
requires(HasSetPropagatedHybridTimeField<Response>)
void SetPropagatedHybridTimeIfHasField(Response& response, server::Clock& clock) {
  response.set_propagated_hybrid_time(clock.Now().ToUint64());
}

template <class Response>
void SetPropagatedHybridTimeIfHasField(Response& response, server::Clock& clock) {}

template <class Response>
concept HasErrorField = requires(Response resp) { resp.error(); };

template <class Response>
  requires(HasErrorField<Response>)
void SetupErrorAndRespond(Response& resp, const Status& status, rpc::RpcContext& context) {
  SetupErrorAndRespond(resp.mutable_error(), status, &context);
}

template <class Response>
void SetupErrorAndRespond(Response& resp, const Status& status, rpc::RpcContext& context) {
  StatusToPB(status, resp.mutable_status());
  context.RespondSuccess();
}

template <class Response>
auto MakeRpcOperationCompletionCallback(
    rpc::RpcContext context,
    Response* response,
    const server::ClockPtr& clock) {
  return [context = std::make_shared<rpc::RpcContext>(std::move(context)),
          response, clock](const Status& status) {
    if (clock) {
      SetPropagatedHybridTimeIfHasField(*response, *clock);
    }
    if (!status.ok()) {
      SetupErrorAndRespond(*response, status, *context);
    } else {
      context->RespondSuccess();
    }
  };
}

struct LeaderTabletPeer {
  tablet::TabletPeerPtr peer;
  tablet::TabletPtr tablet;
  int64_t leader_term = -1;

  bool operator!() const {
    return !peer || !tablet;
  }

  Status FillTerm();
  void FillTabletPeer(TabletPeerTablet source);
};

// Note this method expects that the Resp class must have a field tablet_consensus_info field;
// it is used to piggyback a TabletConsensusInfo for the receiver of this response to refresh
// its meta-cache.
template <class Resp>
void FillTabletConsensusInfo(Resp* resp, TabletIdView tablet_id, tablet::TabletPeerPtr peer) {
  if constexpr (HasTabletConsensusInfo<Resp>::value) {
    auto outgoing_tablet_consensus_info = resp->mutable_tablet_consensus_info();
    if constexpr (std::is_same_v<decltype(outgoing_tablet_consensus_info),
                                 TabletConsensusInfoPB*>) {
      outgoing_tablet_consensus_info->set_tablet_id(tablet_id.data(), tablet_id.size());
    } else {
      outgoing_tablet_consensus_info->dup_tablet_id(tablet_id);
    }

    if (auto consensus = peer->GetRaftConsensus()) {
      *(outgoing_tablet_consensus_info->mutable_consensus_state()) =
          consensus.get()->GetConsensusStateFromCache();
      VLOG(1) << "Sending out Consensus state for tablet: " << tablet_id << ", leader TServer is: "
              << outgoing_tablet_consensus_info->consensus_state().leader_uuid();
    }
  }
}

template <class Resp>
Result<LeaderTabletPeer> LookupLeaderTablet(
    TabletPeerLookupIf* tablet_manager, TabletIdView tablet_id, Resp* resp,
    TabletPeerTablet peer = TabletPeerTablet()) {
  if (peer.tablet_peer) {
    LOG_IF(DFATAL, peer.tablet_peer->tablet_id() != tablet_id)
        << "Mismatching table ids: peer " << peer.tablet_peer->tablet_id() << " vs " << tablet_id;
    LOG_IF(DFATAL, !peer.tablet) << "Empty tablet pointer for tablet id : " << tablet_id;
  } else {
    peer = VERIFY_RESULT(LookupTabletPeer(tablet_manager, tablet_id));
  }
  LeaderTabletPeer result;
  result.FillTabletPeer(std::move(peer));
  auto status = result.FillTerm();
  if(!status.ok()) {
    if(IsErrorCodeNotTheLeader(status)) {
      FillTabletConsensusInfo(resp, tablet_id, result.peer);
    }
    return status;
  }
  return result;
}

// Fills resp's tablet_consensus_info when req's raft_config_opid_index is older than the committed
// config of consensus.
template <class Req, class Resp>
void FillTabletConsensusInfoIfRequestOpIdStale(
    const consensus::RaftConsensus& consensus, const Req& req, Resp* resp) {
  if (req.raft_config_opid_index() >= consensus.GetCachedCommittedConfigOpIndex()) {
    return;
  }
  auto outgoing_tablet_consensus_info = resp->mutable_tablet_consensus_info();
  if constexpr (rpc::IsGoogleProtobuf<Resp>) {
    outgoing_tablet_consensus_info->set_tablet_id(consensus.tablet_id());
  } else {
    outgoing_tablet_consensus_info->dup_tablet_id(consensus.tablet_id());
  }
  *(outgoing_tablet_consensus_info->mutable_consensus_state()) =
      consensus.GetConsensusStateFromCache();
  VLOG(1) << "Sending out Consensus state for tablet: " << consensus.tablet_id()
          << ", leader TServer is: "
          << outgoing_tablet_consensus_info->consensus_state().leader_uuid();
}

template <class Req, class Resp>
void FillTabletConsensusInfoIfRequestOpIdStale(
    tablet::TabletPeerPtr peer, const Req* req, Resp* resp) {
  if constexpr (HasTabletConsensusInfo<Resp>::value) {
    // Present in the response even when not filled.
    resp->mutable_tablet_consensus_info();
    if (auto consensus = peer->GetRaftConsensus()) {
      FillTabletConsensusInfoIfRequestOpIdStale(**consensus, *req, resp);
    }
  }
}

// The "peer" argument could be provided by the caller in case the caller has already performed
// the LookupTabletPeerOrRespond call, and we only need to fill the leader term.
template<class RespClass>
LeaderTabletPeer LookupLeaderTabletOrRespond(
    TabletPeerLookupIf* tablet_manager,
    const std::string& tablet_id,
    RespClass* resp,
    rpc::RpcContext* context,
    TabletPeerTablet peer = TabletPeerTablet()) {
  auto result = LookupLeaderTablet(tablet_manager, tablet_id, resp, std::move(peer));
  if (!result.ok()) {
    SetupErrorAndRespond(resp->mutable_error(), result.status(), context);
    return LeaderTabletPeer();
  }

  resp->clear_error();
  return *result;
}

Result<std::shared_ptr<tablet::AbstractTablet>> GetTablet(
    TabletPeerLookupIf* tablet_manager, TabletIdView tablet_id,
    tablet::TabletPeerPtr tablet_peer, YBConsistencyLevel consistency_level,
    AllowSplitTablet allow_split_tablet, ReadResponseMsg* resp = nullptr);

Status CheckWriteThrottling(double score, tablet::TabletPeer* tablet_peer);

// Returns an INVALID_YSQL_LEASE error if server must not serve a YSQL op with stamp: either this
// server's own YSQL lease is not live, or the stamp's lease epoch is below the floor master has
// propagated for the stamp's host TServer.  Passes when ysql_lease_reject_stale_ops is off, when
// server has no object lock manager (object locking disabled), and when server has no YSQL lease
// at all (lease disabled, or master serving sys catalog requests).
Status CheckYsqlLeaseStamp(const TabletServerIf& server, const LWYsqlLeaseStampPB& stamp);

// Inserts of applied writes do not wait for vector index insert tasks, as they run under the Raft
// lock. So the leader rejects new writes to a table whose vector index has
// vector_index_insert_tasks_soft_limit_percentage of vector_index_max_insert_tasks queued, and the
// xCluster writes to its tablet.
Status CheckVectorIndexWriteThrottling(
    const WriteRequestMsg& req, tablet::Tablet& tablet, tablet::TabletPeer* tablet_peer);

// Whether the batch has neither write pairs nor external transactions to apply.
bool EmptyWriteBatch(const docdb::KeyValueWriteBatchMsg& write_batch);

class CatalogVersionChecker {
 public:
  explicit CatalogVersionChecker(
      std::reference_wrapper<TabletServerIf> tablet_server, bool use_cache = true)
      : tablet_server_(tablet_server.get()), use_cache_(use_cache) {}

  template<class PB>
  Status operator()(const PB& request, bool fail_for_non_breaking_version_change = false) {
    /*
     * Skip catalog version checks when:
     *  - the request does not carry a catalog version, or
     *  - a major version upgrade is in progress as we don't expect the catalog version
     *    to be incremented during the upgrade, or
     *  - the request comes from a transaction that uses object locks because object locks
     *    and invalidation messages will ensure that any DML/ DDL reads the latest catalog
     *    data that is required (similar to PG). DocDB Schema-level safety is still enforced
     *    separately via per-table schema version checks.
     */
    if (!(request.has_ysql_db_catalog_version() || request.has_ysql_catalog_version()) ||
        tablet_server_.SkipCatalogVersionChecks() || request.using_table_locks_globally()) {
      VLOG(1) << "Skipping catalog version check for request: "
                << request.ShortDebugString();
      return Status::OK();
    }
    SCHECK(!(request.has_ysql_db_catalog_version() && request.has_ysql_catalog_version()),
          InvalidArgument,
          "Both fields ysql_db_catalog_version and ysql_catalog_version are set");
    auto version_info = VERIFY_RESULT(FetchVersionInfo(request));
    if (!tserver_version_info_) {
      auto [catalog_version, breaking_version] = GetCatalogVersion(version_info.db_oid);
      tserver_version_info_.emplace(version_info.db_oid, catalog_version, breaking_version);
    }

    VLOG(2) << "Request: " << request.ShortDebugString()
            << ", Tserver version info: "
            << tserver_version_info_->db_oid.value_or(0) << ", " << tserver_version_info_->version
            << ", " << tserver_version_info_->breaking_version
            << ", fail_for_non_breaking_version_change: " << fail_for_non_breaking_version_change
            << ", Received version info: "
            << version_info.db_oid.value_or(0) << ", " << version_info.version;

    SCHECK_EQ(
        tserver_version_info_->db_oid, version_info.db_oid,
        InvalidArgument, "Different db_oid values are not expected");

    const auto base_msg = "The catalog snapshot used for this transaction has been invalidated";
    if (version_info.version < tserver_version_info_->breaking_version) {
      auto detailed_msg = Format(
          "$0. Received from PG: $1, expected to be >= breaking catalog version: $2",
          base_msg, version_info.version, tserver_version_info_->breaking_version);
      LOG(ERROR) << detailed_msg;
      return STATUS(
          QLError, FLAGS_TEST_hide_details_for_pg_regress ? base_msg : detailed_msg,
          TabletServerError(TabletServerErrorPB::MISMATCHED_SCHEMA));
    }

    if (fail_for_non_breaking_version_change &&
        (tserver_version_info_->version > version_info.version)) {
      auto detailed_msg = Format(
          "$0. Received from PG: $1, actual catalog version: $2",
          base_msg, version_info.version, tserver_version_info_->version);
      LOG(ERROR) << detailed_msg;
      return STATUS(
          QLError, FLAGS_TEST_hide_details_for_pg_regress ? base_msg : detailed_msg,
          TabletServerError(TabletServerErrorPB::MISMATCHED_SCHEMA));
    }
    return Status::OK();
  }

 private:
  using DbOid = std::optional<uint32_t>;

  struct VersionInfo {
    DbOid db_oid;
    uint64_t version;
    uint64_t breaking_version;

    VersionInfo(DbOid db_oid_, uint64_t version_, uint64_t breaking_version_)
        : db_oid(db_oid_), version(version_), breaking_version(breaking_version_) {}

    friend bool operator==(const VersionInfo&, const VersionInfo&) = default;
  };

  template <class PB>
  Result<VersionInfo> FetchVersionInfo(const PB& request) const {
    if (request.has_ysql_catalog_version()) {
      return VersionInfo(std::nullopt, request.ysql_catalog_version(), 0);
    }
    DCHECK(request.has_ysql_db_catalog_version());
    SCHECK(request.has_ysql_db_oid(), InvalidArgument, "ysql_db_oid is not specified");
    return VersionInfo(request.ysql_db_oid(), request.ysql_db_catalog_version(), 0);
  }

  [[nodiscard]] std::pair<uint64_t, uint64_t> GetCatalogVersion(DbOid db_oid) const;

  TabletServerIf& tablet_server_;
  const bool use_cache_;
  std::optional<VersionInfo> tserver_version_info_;
};

}  // namespace yb::tserver

// Macro helpers.

#define RETURN_UNKNOWN_ERROR_IF_NOT_OK(s, resp, context)       \
  do {                                                         \
    Status ss = s;                                             \
    if (PREDICT_FALSE(!ss.ok())) {                             \
      SetupErrorAndRespond((resp)->mutable_error(), ss,        \
                           (context));                         \
      return;                                                  \
    }                                                          \
  } while (0)
