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
// Tool to query tablet server operational data

#include <memory>

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_service.proxy.h"

#include "yb/common/common_flags.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"
#include "yb/common/schema.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/dockv/partition.h"

#include "yb/qlexpr/ql_rowblock.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/secure_stream.h"

#include "yb/server/server_base.proxy.h"

#include "yb/tablet/tablet.pb.h"

#include "yb/tools/tools_utils.h"

#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/faststring.h"
#include "yb/util/flags.h"
#include "yb/util/jsonwriter.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/protobuf_util.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/stol_utils.h"
#include "yb/util/uuid.h"

using yb::cdc::CDCServiceProxy;
using yb::cdc::UpdateCdcReplicatedIndexRequestPB;
using yb::cdc::UpdateCdcReplicatedIndexResponsePB;
using yb::consensus::ConsensusServiceProxy;
using yb::consensus::RaftConfigPB;
using yb::consensus::StartRemoteBootstrapRequestPB;
using yb::consensus::StartRemoteBootstrapResponsePB;
using yb::rpc::Messenger;
using yb::rpc::MessengerBuilder;
using yb::rpc::RpcController;
using yb::server::ReloadCertificatesRequestPB;
using yb::server::ReloadCertificatesResponsePB;
using yb::server::ServerStatusPB;
using yb::tablet::TabletStatusPB;
using yb::tserver::AlterTabletTierRequestPB;
using yb::tserver::AlterTabletTierResponsePB;
using yb::tserver::ClearAllMetaCachesOnServerRequestPB;
using yb::tserver::ClearAllMetaCachesOnServerResponsePB;
using yb::tserver::ClearUniverseUuidRequestPB;
using yb::tserver::ClearUniverseUuidResponsePB;
using yb::tserver::ClearYCQLMetaDataCacheOnServerRequestPB;
using yb::tserver::ClearYCQLMetaDataCacheOnServerResponsePB;
using yb::tserver::CountIntentsRequestPB;
using yb::tserver::CountIntentsResponsePB;
using yb::tserver::DeleteTabletRequestPB;
using yb::tserver::DeleteTabletResponsePB;
using yb::tserver::FlushTabletsRequestPB;
using yb::tserver::FlushTabletsResponsePB;
using yb::tserver::GetSplitKeyRequestPB;
using yb::tserver::GetSplitKeyResponsePB;
using yb::tserver::GetTabletTierInfoRequestPB;
using yb::tserver::GetTabletTierInfoResponsePB;
using yb::tserver::TierMigrationStatusPB;
using yb::tserver::TierPathInfoPB;
using yb::tserver::IsTabletServerReadyRequestPB;
using yb::tserver::IsTabletServerReadyResponsePB;
using yb::tserver::ListMasterServersRequestPB;
using yb::tserver::ListMasterServersResponsePB;
using yb::tserver::ListTabletsRequestPB;
using yb::tserver::ListTabletsResponsePB;
using yb::tserver::ReleaseObjectLockRequestPB;
using yb::tserver::ReleaseObjectLockResponsePB;
using yb::tserver::TabletServerAdminServiceProxy;
using yb::tserver::TabletServerServiceProxy;
using yb::tserver::VerifyVectorIndexesRequestPB;
using yb::tserver::VerifyVectorIndexesResponsePB;

const char* const kListTabletsOp = "list_tablets";
const char* const kVerifyTabletOp = "verify_tablet";
const char* const kAreTabletsRunningOp = "are_tablets_running";
const char* const kIsServerReadyOp = "is_server_ready";
const char* const kSetFlagOp = "set_flag";
const char* const kValidateFlagValueOp = "validate_flag_value";
const char* const kRefreshFlagsOp = "refresh_flags";
const char* const kTabletStateOp = "get_tablet_state";
const char* const kDeleteTabletOp = "delete_tablet";
const char* const kUnsafeConfigChange = "unsafe_config_change";
const char* const kCurrentHybridTime = "current_hybrid_time";
const char* const kStatus = "status";
const char* const kCountIntents = "count_intents";
const char* const kFlushTabletOp = "flush_tablet";
const char* const kGetSplitKeyOp = "get_split_key";
const char* const kFlushAllTabletsOp = "flush_all_tablets";
const char* const kFlushVectorIndexOp = "flush_vector_index";
const char* const kCompactTabletOp = "compact_tablet";
const char* const kCompactAllTabletsOp = "compact_all_tablets";
const char* const kAlterTabletTierOp = "alter_tablet_tier";
const char* const kGetTabletTierInfoOp = "get_tablet_tier_info";
const char* const kCompactVectorIndexOp = "compact_vector_index";
const char* const kVerifyVectorIndexesOp = "verify_vector_indexes";
const char* const kReloadCertificatesOp = "reload_certificates";
const char* const kRemoteBootstrapOp = "remote_bootstrap";
const char* const kListMasterServersOp = "list_master_servers";
const char* const kClearAllMetaCachesOnServerOp = "clear_server_metacache";
const char* const kClearUniverseUuidOp = "clear_universe_uuid";
const char* const kClearYCQLMetaDataCacheOnServerOp = "clear_ycql_metadatacache";
const char* const kReleaseAllLocksForTxnOp = "unsafe_release_all_locks_for_txn";
const char* const kDumpTabletDataOp = "dump_tablet_data";
const char* const kCdcReleaseBarriersOnTabletOp = "cdc_release_barriers_on_tablet";

DEFINE_NON_RUNTIME_string(server_address,
    "localhost", "Address of server to run against");

DEFINE_NON_RUNTIME_int64(timeout_ms, 1000 * 60, "RPC timeout in milliseconds");

DEFINE_NON_RUNTIME_bool(force, false, "set_flag: If true, allows command to set a flag "
    "which is not explicitly marked as runtime-settable. Such flag changes may be "
    "simply ignored on the server, or may cause the server to crash. "
    "delete_tablet: If true, command will delete the tablet and remove the tablet "
    "from the memory, otherwise tablet metadata will be kept in memory with state "
    "TOMBSTONED.");

DEFINE_NON_RUNTIME_bool(flag_validate, true,
    "set_flag: If true (default), validates the flag value "
    "before setting it. Use --novalidate to skip validation and force the change.");

DEFINE_NON_RUNTIME_bool(remove_corrupt_data_blocks_unsafe, false,
    "UNSAFE: If true, allows command to remove corrupt data blocks if found. This will result in "
    "data loss. Use with extra care only when/while no other options are available.");
TAG_FLAG(remove_corrupt_data_blocks_unsafe, advanced);
TAG_FLAG(remove_corrupt_data_blocks_unsafe, hidden);
TAG_FLAG(remove_corrupt_data_blocks_unsafe, unsafe);

DEFINE_NON_RUNTIME_bool(exclude_vector_indexes, false,
    "If true, vector indexes are excluded from compaction operations.");

DEFINE_NON_RUNTIME_uint32(read_time_wait_ms, kDumpTabletDataMaxReadTimeWaitMsDefault,
    "dump_tablet_data: how long the server may wait for safe time to reach read_ht before failing. "
    "0 fails immediately. Ignored when no read_ht is given.");

DEFINE_NON_RUNTIME_bool(show_details, false,
    "get_tablet_tier_info: If true, show the full picture -- every tier_paths entry (including "
    "disks with no live SSTs) with its on-disk path, the home/WAL directories, and diagnostic "
    "counters even when they are zero. By default the output is trimmed to what the tablet's "
    "placement and any in-flight migration actually look like.");

PB_ENUM_FORMATTERS(yb::consensus::LeaderLeaseStatus);

// Check that the value of argc matches what's expected, otherwise return a
// non-zero exit code. Should be used in main().
#define CHECK_ARGC_OR_RETURN_WITH_USAGE(op, expected) \
  do { \
    const std::string& _op = (op); \
    const int _expected = (expected); \
    if (argc != _expected) { \
      /* We substract 2 from _expected because we don't want to count argv[0] or [1]. */ \
      std::cerr << "Invalid number of arguments for " << _op \
                << ": expected " << (_expected - 2) << " arguments" << std::endl; \
      google::ShowUsageWithFlagsRestrict(argv[0], __FILE__); \
      return 2; \
    } \
  } while (0);

// Invoke 'to_call' and check its result. If it failed, print 'to_prepend' and
// the error to cerr and return a non-zero exit code. Should be used in main().
#define RETURN_NOT_OK_PREPEND_FROM_MAIN(to_call, to_prepend) \
  do { \
    ::yb::Status s = ::yb::tools::AddClientCertificateHint(to_call); \
    if (!s.ok()) { \
      std::cerr << (to_prepend) << ": " << s.ToString() << std::endl; \
      return 1; \
    } \
  } while (0);

namespace yb {
namespace tools {

using StatusAndSchemaPB = ListTabletsResponsePB::StatusAndSchemaPB;
using MasterServerAndTypePB = ListMasterServersResponsePB::MasterServerAndTypePB;

class TsAdminClient {
 public:
  // Creates an admin client for host/port combination e.g.,
  // "localhost" or "127.0.0.1:7050".
  TsAdminClient(std::string addr, int64_t timeout_millis);

  ~TsAdminClient();

  // Initialized the client and connects to the specified tablet
  // server.
  Status Init();

  // Make a generic proxy to the given address. Use generic_proxy_ instead for connections
  // to the address this client is pointed at.
  Result<std::shared_ptr<server::GenericServiceProxy>> MakeGenericServiceProxy(
      const std::string& addr);

  // Sets 'tablets' a list of status information for all tablets on a
  // given tablet server.
  Status ListTablets(std::vector<StatusAndSchemaPB>* tablets);

  // Gets the number of tablets waiting to be bootstrapped and prints to console.
  Status GetNumUnbootstrappedTablets(int64_t* num_unbootstrapped_tablets);

  // Sets the gflag 'flag' to 'val' on the remote server via RPC.
  // If 'force' is true, allows setting flags even if they're not marked as
  // safe to change at runtime.
  Status SetFlag(const std::string& flag, const std::string& val,
                 bool force);

  // Validates the value of a flag without actually setting it.
  Status ValidateFlagValue(const std::string& flag, const std::string& val);

  // Refreshes all gflags on the remote server to the flagfile, via RPC.
  Status RefreshFlags();

  // Get the schema for the given tablet.
  Status GetTabletSchema(const std::string& tablet_id, SchemaPB* schema);

  // Print the consensus state to the console.
  Status PrintConsensusState(const std::string& tablet_id);

  // Delete a tablet replica from the specified peer.
  // The 'reason' string is passed to the tablet server, used for logging.
  Status DeleteTablet(
      const TabletId& tablet_id,
      const std::string& reason,
      tablet::TabletDataState delete_type);

  Status UnsafeConfigChange(
      const TabletId& tablet_id, const std::vector<std::string>& peers);


  // Sets hybrid_time to the value of the tablet server's current hybrid_time.
  Status CurrentHybridTime(uint64_t* hybrid_time);

  // Get the server status
  Status GetStatus(ServerStatusPB* pb, const std::string& addr = "");

  // Count write intents on all tablets.
  Status CountIntents(int64_t* num_intents);

  // Flush or compact a given tablet on a given tablet server.
  // If 'tablet_id' is empty string, flush or compact all tablets.
  Status FlushOrCompactTablets(bool is_compaction, const TabletId& tablet_id);

  // Prints the split keys that would divide the given tablet into 'split_factor' pieces.
  Status GetSplitKey(const TabletId& tablet_id, int split_factor);

  // For a given tablet, flush or compact vector index chunks for the provided vector indexes.
  // If vector indexes are empty, do the operation for all vector indexes for the given tablet.
  Status FlushOrCompactVectorIndex(
      bool is_compaction, const TabletId& tablet_id, const TableIds& vector_index_ids);

  // Checks the vector indexes of the tablet replicas on this tablet server against their indexed
  // tables, see CheckVectorIndex. An empty tablet_id means every tablet of the server,
  // empty vector_index_ids means every vector index of the tablet. Fails when an inconsistency is
  // found or an index could not be checked.
  Status VerifyVectorIndexes(const TabletId& tablet_id, const TableIds& vector_index_ids);

  // Records target_tier as the tablet replica's placement intent and starts moving its SSTs
  // there. Returns as soon as the moves are scheduled; poll GetTabletTierInfo for progress. See
  // AlterTabletTierRequestPB.
  Status AlterTabletTier(const TabletId& tablet_id, const std::string& target_tier);

  // Reports which tier(s)/directories the given tablet's live SSTs currently occupy.
  Status GetTabletTierInfo(const TabletId& tablet_id);

  // Verify the given tablet against its indexes
  // Assume the tablet belongs to a main table
  Status VerifyTablet(
      const std::string& tablet_id,
      const std::vector<std::string>& index_ids,
      const std::string& start_key,
      const int num_rows);

  // Trigger a reload of TLS certificates.
  Status ReloadCertificates();

  // Performs a manual remote bootstrap onto `target_server` for a given tablet.
  Status RemoteBootstrap(const std::string& target_server, const std::string& tablet_id);

  // List information for all master servers.
  Status ListMasterServers();

  Status ClearAllMetaCachesOnServer();

  Status ClearYCQLMetaDataCacheOnServer();

  // Clear Universe Uuid.
  Status ClearUniverseUuid();

  Status ReleaseAllLocksForTxn(
      const std::string& txn_id_str, const std::string& subtxn_id);

  Status DumpTabletData(
      const std::string& tablet_id, const std::string& dest_path, int64_t read_ht,
      uint32_t read_time_wait_ms);

  Status CdcReleaseBarriersOnTablet(const TabletId& tablet_id);

 private:
  Status FlushOrCompactsTabletsImpl(
      bool is_compaction,
      const TabletId& tablet_id,
      const TableIds& vector_index_ids,
      tablet::FlushCompactFlags flags);

  std::string addr_;
  MonoDelta timeout_;
  bool initted_;
  std::unique_ptr<rpc::SecureContext> secure_context_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::shared_ptr<server::GenericServiceProxy> generic_proxy_;
  std::unique_ptr<tserver::TabletServerServiceProxy> ts_proxy_;
  std::unique_ptr<tserver::TabletServerAdminServiceProxy> ts_admin_proxy_;
  std::unique_ptr<consensus::ConsensusServiceProxy> cons_proxy_;
  std::unique_ptr<cdc::CDCServiceProxy> cdc_proxy_;

  DISALLOW_COPY_AND_ASSIGN(TsAdminClient);
};

TsAdminClient::TsAdminClient(std::string addr, int64_t timeout_millis)
    : addr_(std::move(addr)),
      timeout_(MonoDelta::FromMilliseconds(timeout_millis)),
      initted_(false) {}

TsAdminClient::~TsAdminClient() {
  if (messenger_) {
    messenger_->Shutdown();
  }
}

Status TsAdminClient::Init() {
  CHECK(!initted_);

  HostPort host_port;
  RETURN_NOT_OK(host_port.ParseString(addr_, tserver::TabletServer::kDefaultPort));
  auto messenger_builder = MessengerBuilder("ts-cli");
  secure_context_ = VERIFY_RESULT(CreateSecureContextIfNeeded(messenger_builder));
  messenger_ = VERIFY_RESULT(messenger_builder.Build());

  rpc::ProxyCache proxy_cache(messenger_.get());

  generic_proxy_.reset(new server::GenericServiceProxy(&proxy_cache, host_port));
  ts_proxy_.reset(new TabletServerServiceProxy(&proxy_cache, host_port));
  ts_admin_proxy_.reset(new TabletServerAdminServiceProxy(&proxy_cache, host_port));
  cons_proxy_.reset(new ConsensusServiceProxy(&proxy_cache, host_port));
  cdc_proxy_.reset(new CDCServiceProxy(&proxy_cache, host_port));
  initted_ = true;

  VLOG(1) << "Connected to " << addr_;

  return Status::OK();
}

Result<std::shared_ptr<server::GenericServiceProxy>> TsAdminClient::MakeGenericServiceProxy(
    const std::string& addr) {
  HostPort host_port;
  RETURN_NOT_OK(host_port.ParseString(addr, tserver::TabletServer::kDefaultPort));

  rpc::ProxyCache proxy_cache(messenger_.get());

  auto proxy = std::make_shared<server::GenericServiceProxy>(&proxy_cache, host_port);

  VLOG(1) << "Connected to " << addr;

  return proxy;
}

Status TsAdminClient::ListTablets(std::vector<StatusAndSchemaPB>* tablets) {
  CHECK(initted_);

  ListTabletsRequestPB req;
  ListTabletsResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->ListTablets(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  tablets->assign(resp.status_and_schema().begin(), resp.status_and_schema().end());

  return Status::OK();
}

Status TsAdminClient::GetNumUnbootstrappedTablets(int64_t* num_unbootstrapped_tablets) {
  CHECK(initted_);

  IsTabletServerReadyRequestPB req;
  IsTabletServerReadyResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->IsTabletServerReady(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << resp.num_tablets_not_running() << "/" << resp.total_tablets()
            << " tablets are not yet bootstrapped" << std::endl;
  *num_unbootstrapped_tablets = resp.num_tablets_not_running();

  return Status::OK();
}

Status TsAdminClient::SetFlag(const std::string& flag, const std::string& val,
                              bool force) {
  server::SetFlagRequestPB req;
  server::SetFlagResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  req.set_flag(flag);
  req.set_value(val);
  req.set_force(force);

  RETURN_NOT_OK(generic_proxy_->SetFlag(req, &resp, &rpc));
  switch (resp.result()) {
    case server::SetFlagResponsePB::SUCCESS:
      return Status::OK();
    case server::SetFlagResponsePB::NOT_SAFE:
      return STATUS(RemoteError, resp.msg() + " (use --force flag to allow anyway)");
    default:
      return STATUS(RemoteError, resp.ShortDebugString());
  }
}

Status TsAdminClient::ValidateFlagValue(const std::string& flag, const std::string& val) {
  server::ValidateFlagValueRequestPB req;
  server::ValidateFlagValueResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  auto* flag_pb = req.add_flags();
  flag_pb->set_name(flag);
  flag_pb->set_value(val);

  RETURN_NOT_OK(generic_proxy_->ValidateFlagValue(req, &resp, &rpc));
  if (resp.errors_size() > 0) {
    const auto& first_error = *resp.errors().begin();
    return STATUS_FORMAT(
        InvalidArgument, "Flag validation failed for '$0': $1", first_error.first,
        first_error.second);
  }
  return Status::OK();
}

Status TsAdminClient::RefreshFlags() {
  server::RefreshFlagsRequestPB req;
  server::RefreshFlagsResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);

  return generic_proxy_->RefreshFlags(req, &resp, &rpc);
}

Status TsAdminClient::VerifyTablet(
    const std::string& tablet_id,
    const std::vector<std::string>& index_ids,
    const std::string& start_key,
    const int num_rows) {
  tserver::VerifyTableRowRangeRequestPB req;
  tserver::VerifyTableRowRangeResponsePB resp;

  req.set_tablet_id(tablet_id);
  req.set_start_key("");
  req.set_num_rows(num_rows);
  for (const std::string& str : index_ids) {
    req.add_index_ids(str);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);

  RETURN_NOT_OK(ts_proxy_->VerifyTableRowRange(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Reporting VerifyJob stats." << std::endl;
  for (auto it = resp.consistency_stats().begin(); it != resp.consistency_stats().end(); it++) {
    std::cout << "VerifyJob found " << it->second << " mismatched rows for index " << it->first
              << std::endl;
  }

  return Status::OK();
}

Status TsAdminClient::GetTabletSchema(const std::string& tablet_id,
                                      SchemaPB* schema) {
  VLOG(1) << "Fetching schema for tablet " << tablet_id;
  std::vector<StatusAndSchemaPB> tablets;
  RETURN_NOT_OK(ListTablets(&tablets));
  for (const StatusAndSchemaPB& pair : tablets) {
    if (pair.tablet_status().tablet_id() == tablet_id) {
      *schema = pair.schema();
      return Status::OK();
    }
  }
  return STATUS(NotFound, "Cannot find tablet", tablet_id);
}

Status TsAdminClient::PrintConsensusState(const std::string& tablet_id) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  consensus::GetConsensusStateRequestPB cons_reqpb;
  cons_reqpb.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  cons_reqpb.set_tablet_id(tablet_id);

  consensus::GetConsensusStateResponsePB cons_resp_pb;
  RpcController rpc;
  RETURN_NOT_OK_PREPEND(
      cons_proxy_->GetConsensusState(cons_reqpb, &cons_resp_pb, &rpc),
      "Failed to query tserver for consensus state");
  std::cout << "Lease-Status"
            << "\t\t"
            << " Leader-UUID ";
  std::cout << PBEnumToString(cons_resp_pb.leader_lease_status()) << "\t\t"
            << cons_resp_pb.cstate().leader_uuid();

  return Status::OK();
}

Status TsAdminClient::DeleteTablet(const std::string& tablet_id,
                                   const std::string& reason,
                                   tablet::TabletDataState delete_type) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  DeleteTabletRequestPB req;
  DeleteTabletResponsePB resp;
  RpcController rpc;

  req.set_tablet_id(tablet_id);
  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_reason(reason);
  req.set_delete_type(delete_type);
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(ts_admin_proxy_->DeleteTablet(req, &resp, &rpc),
                        "DeleteTablet() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to delete tablet: ",
                           resp.error().ShortDebugString());
  }

  std::stringstream out;
  JsonWriter jw(&out, JsonWriter::PRETTY);
  jw.StartObject();

  jw.String("message");
  jw.String("DeleteTablet RPC completed successfully.");

  jw.String("tablet_id");
  jw.String(tablet_id);

  if (resp.has_table_name()) {
    jw.String("table_name");
    jw.String(resp.table_name());
  }

  jw.String("details");
  jw.StartObject();

  if (resp.has_prev_data_state()) {
    jw.String("previous_data_state");
    jw.String(tablet::TabletDataState_Name(resp.prev_data_state()));
  }
  if (resp.has_final_data_state()) {
    jw.String("final_data_state");
    jw.String(tablet::TabletDataState_Name(resp.final_data_state()));
  }

  jw.String("affected_directories");
  jw.StartArray();
  for (const auto& dir : resp.directories()) {
    jw.StartObject();
    jw.String("path");
    jw.String(dir.path());
    jw.String("still_present_after");
    jw.Bool(dir.still_present_after());
    jw.EndObject();
  }
  jw.EndArray();

  jw.EndObject();  // details
  jw.EndObject();

  std::cout << out.str() << std::endl;
  return Status::OK();
}

Status TsAdminClient::UnsafeConfigChange(const std::string& tablet_id,
                                         const std::vector<std::string>& peers) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  if (peers.empty()) {
    return STATUS(InvalidArgument, "No peer UUIDs specified for the new config");
  }
  RaftConfigPB new_config;
  for (const auto& arg : peers) {
    consensus::RaftPeerPB new_peer;
    new_peer.set_permanent_uuid(arg);
    new_config.add_peers()->CopyFrom(new_peer);
  }

  // Send a request to replace the config to node dst_address.
  consensus::UnsafeChangeConfigRequestPB req;
  consensus::UnsafeChangeConfigResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_tablet_id(tablet_id);
  req.set_caller_id("yb-ts-cli");
  *req.mutable_new_config() = new_config;
  RETURN_NOT_OK(cons_proxy_->UnsafeChangeConfig(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return Status::OK();
}

Status TsAdminClient::CurrentHybridTime(uint64_t* hybrid_time) {
  server::ServerClockRequestPB req;
  server::ServerClockResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(generic_proxy_->ServerClock(req, &resp, &rpc));
  CHECK(resp.has_hybrid_time()) << resp.DebugString();
  *hybrid_time = resp.hybrid_time();
  return Status::OK();
}

Status TsAdminClient::GetStatus(ServerStatusPB* pb, const std::string& addr) {
  auto proxy = addr.empty() || addr == addr_
      ? generic_proxy_
      : VERIFY_RESULT(MakeGenericServiceProxy(addr));

  server::GetStatusRequestPB req;
  server::GetStatusResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(proxy->GetStatus(req, &resp, &rpc));
  CHECK(resp.has_status()) << resp.DebugString();
  pb->Swap(resp.mutable_status());
  return Status::OK();
}

Status TsAdminClient::CountIntents(int64_t* num_intents) {
  CountIntentsRequestPB req;
  CountIntentsResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_admin_proxy_->CountIntents(req, &resp, &rpc));
  *num_intents = resp.num_intents();
  return Status::OK();
}

Status TsAdminClient::FlushOrCompactsTabletsImpl(
    bool is_compaction, const TabletId& tablet_id,
    const TableIds& vector_index_ids, tablet::FlushCompactFlags flags) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  FlushTabletsRequestPB req;
  FlushTabletsResponsePB resp;
  RpcController rpc;

  if (!tablet_id.empty()) {
    req.add_tablet_ids(tablet_id);
    req.set_all_tablets(false);
  } else {
    req.set_all_tablets(true);
  }

  req.set_remove_corrupt_data_blocks_unsafe(FLAGS_remove_corrupt_data_blocks_unsafe);
  req.set_flags(flags);
  for (const auto& index_id : vector_index_ids) {
    req.add_vector_index_ids(index_id);
  }

  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_operation(is_compaction ? tserver::FlushTabletsRequestPB::COMPACT
                                  : tserver::FlushTabletsRequestPB::FLUSH);
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(ts_admin_proxy_->FlushTablets(req, &resp, &rpc),
                        "FlushTablets() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to flush tablet: ",
                           resp.error().ShortDebugString());
  }
  std::cout << "Successfully " << (is_compaction ? "compacted " : "flushed ")
            << (tablet_id.empty() ? "all tablets" : "tablet <" + tablet_id + ">")
            << std::endl;
  return Status::OK();
}

Status TsAdminClient::FlushOrCompactTablets(bool is_compaction, const TabletId& tablet_id) {
  SCHECK(is_compaction || !FLAGS_exclude_vector_indexes, InvalidArgument,
         "Flag '--exclude-vector-indexes' is not applicable for flush operations.");
  const auto flags = is_compaction && FLAGS_exclude_vector_indexes ?
      tablet::FLUSH_COMPACT_VECTOR_INDEX_EXCLUDED : tablet::FLUSH_COMPACT_DEFAULT;
  return FlushOrCompactsTabletsImpl(is_compaction, tablet_id, /* vector_index_ids */ {}, flags);
}

Status TsAdminClient::FlushOrCompactVectorIndex(
    bool is_compaction, const TabletId& tablet_id, const TableIds& vector_index_ids) {
  return FlushOrCompactsTabletsImpl(
      is_compaction, tablet_id, vector_index_ids, tablet::FLUSH_COMPACT_VECTOR_INDEX_ONLY);
}

namespace {

// The ybctid in the bytea literal format of ysqlsh, e.g. to look the row up by ybctid.
std::string YbctidToString(bool present, const std::string& ybctid) {
  return present ? "\\x" + strings::b2a_hex(ybctid) : "<none>";
}

} // namespace

Status TsAdminClient::VerifyVectorIndexes(
    const TabletId& tablet_id, const TableIds& vector_index_ids) {
  VerifyVectorIndexesRequestPB req;
  VerifyVectorIndexesResponsePB resp;
  RpcController rpc;

  req.set_tablet_id(tablet_id);
  for (const auto& vector_index_id : vector_index_ids) {
    req.add_index_table_ids(vector_index_id);
  }
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(
      ts_proxy_->VerifyVectorIndexes(req, &resp, &rpc), "VerifyVectorIndexes() failed");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  // Also the case for a server which predates the check.
  if (resp.checks().empty()) {
    std::cout << "No vector indexes checked" << std::endl;
    SCHECK_FORMAT(
        tablet_id.empty(), NotFound, "No vector indexes checked on tablet $0", tablet_id);
    return Status::OK();
  }
  size_t num_inconsistencies = 0;
  size_t num_unchecked = 0;
  for (const auto& check : resp.checks()) {
    std::cout << "Tablet " << check.tablet_id() << " (" << PeerRole_Name(check.role())
              << "), vector index " << check.index_table_id() << ": ";
    if (check.has_status()) {
      ++num_unchecked;
      std::cout << "not checked: " << StatusFromPB(check.status()) << std::endl;
      continue;
    }
    const auto& result = check.result();
    num_inconsistencies += result.inconsistencies_size();
    std::cout << result.num_vectors() << " vectors, " << result.num_invisible_vectors()
              << " invisible vectors, ";
    if (result.num_ineligible_vectors()) {
      std::cout << result.num_ineligible_vectors()
                << " ineligible vectors (zero vectors in a cosine index, recreate the index), ";
    }
    std::cout << result.num_rows() << " rows, "
              << result.inconsistencies_size() << " inconsistencies"
              << (result.truncated() ? " (truncated)" : "") << std::endl;
    for (const auto& inconsistency : result.inconsistencies()) {
      std::cout << "  " << tablet::VectorIndexInconsistencyKind_Name(inconsistency.kind())
                << ": vector " << Uuid::TryFullyDecode(inconsistency.vector_id()).ToString()
                << ", ybctid " << YbctidToString(inconsistency.has_ybctid(), inconsistency.ybctid())
                << ", index ybctid "
                << YbctidToString(inconsistency.has_index_ybctid(), inconsistency.index_ybctid());
      if (!inconsistency.details().empty()) {
        std::cout << ", " << inconsistency.details();
      }
      std::cout << std::endl;
    }
  }
  if (num_inconsistencies || num_unchecked) {
    return STATUS_FORMAT(
        Corruption, "Found $0 inconsistencies, $1 vector indexes not checked",
        num_inconsistencies, num_unchecked);
  }
  return Status::OK();
}

Status TsAdminClient::GetSplitKey(const TabletId& tablet_id, int split_factor) {
  GetSplitKeyRequestPB req;
  GetSplitKeyResponsePB resp;
  RpcController rpc;

  req.set_tablet_id(tablet_id);
  req.set_split_factor(split_factor);
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(ts_proxy_->GetSplitKey(req, &resp, &rpc), "GetSplitKey() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to get split key: ", resp.error().ShortDebugString());
  }

  for (const auto& partition_key : resp.split_partition_keys()) {
    std::cout << "Partition split key: " << strings::b2a_hex(partition_key) << std::endl;
  }
  for (const auto& encoded_key : resp.split_encoded_keys()) {
    std::cout << "Encoded split key: " << strings::b2a_hex(encoded_key) << std::endl;
  }
  return Status::OK();
}

Status TsAdminClient::AlterTabletTier(
    const TabletId& tablet_id, const std::string& target_tier) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  AlterTabletTierRequestPB req;
  AlterTabletTierResponsePB resp;
  RpcController rpc;

  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_tablet_id(tablet_id);
  req.set_target_tier(target_tier);
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(ts_admin_proxy_->AlterTabletTier(req, &resp, &rpc),
                        "AlterTabletTier() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to alter tablet tier: ",
                           resp.error().ShortDebugString());
  }

  const auto& migration = resp.migration();
  std::cout << "Tablet <" << tablet_id << "> target tier set to <" << target_tier
            << ">: migration " << TierMigrationStatusPB::State_Name(migration.state())
            << (migration.migration_pass_in_flight() ? ", migration pass in flight" : "") << ", "
            << migration.files_moved() << "/" << migration.files_total()
            << " SST file(s) of the current pass moved. Use get_tablet_tier_info to poll progress."
            << std::endl;
  return Status::OK();
}

Status TsAdminClient::GetTabletTierInfo(const TabletId& tablet_id) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  GetTabletTierInfoRequestPB req;
  GetTabletTierInfoResponsePB resp;
  RpcController rpc;

  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_tablet_id(tablet_id);
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(ts_admin_proxy_->GetTabletTierInfo(req, &resp, &rpc),
                        "GetTabletTierInfo() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to get tablet tier info: ",
                           resp.error().ShortDebugString());
  }

  // -show_details shows every disk this replica knows about; by default we only show disks
  // that currently hold at least one live SST, since most of the table is normally empty and
  // just adds noise. If none of them do (e.g. a freshly-created, never-flushed tablet), fall
  // back to showing all of them rather than printing an empty table.
  std::vector<const TierPathInfoPB*> rows_to_show;
  for (const auto& tp : resp.tier_paths()) {
    if (FLAGS_show_details || tp.sst_count() > 0) {
      rows_to_show.push_back(&tp);
    }
  }
  if (rows_to_show.empty()) {
    for (const auto& tp : resp.tier_paths()) {
      rows_to_show.push_back(&tp);
    }
  }

  const TierPathInfoPB* home = nullptr;
  for (const auto& tp : resp.tier_paths()) {
    if (tp.is_home()) {
      home = &tp;
      break;
    }
  }

  std::stringstream out;
  JsonWriter jw(&out, JsonWriter::PRETTY);
  jw.StartObject();

  jw.String("tablet_id");
  jw.String(tablet_id);

  jw.String("current_tier");
  if (resp.has_current_tier()) {
    jw.String(resp.current_tier());
  } else {
    jw.Null();
  }

  jw.String("target_tier");
  if (resp.has_target_tier()) {
    jw.String(resp.target_tier());
  } else {
    jw.Null();
  }

  // Disk-level plumbing: which path_id the target tier resolved to, where the superblock/MANIFEST
  // live (never moves), and the tier-agnostic WAL directory. Interesting when debugging placement,
  // just noise the rest of the time.
  if (FLAGS_show_details) {
    if (resp.has_target_tier()) {
      jw.String("target_tier_path_id");
      jw.Uint(resp.target_tier_path_id());
    }
    if (home != nullptr) {
      jw.String("home_tier");
      jw.String(home->tier());
      jw.String("home_path_id");
      jw.Uint(home->path_id());
      jw.String("home_dir");
      jw.String(home->path());
    }
    jw.String("wal_dir");
    jw.String(resp.wal_dir());
  }

  // Should always be 0, so only worth surfacing when it isn't (or when asked for everything).
  if (FLAGS_show_details || resp.unmatched_sst_count() > 0) {
    jw.String("unmatched_sst_count");
    jw.Uint(resp.unmatched_sst_count());
  }

  if (resp.has_migration()) {
    const auto& migration = resp.migration();
    jw.String("migration");
    jw.StartObject();
    jw.String("state");
    jw.String(TierMigrationStatusPB::State_Name(migration.state()));
    jw.String("migration_pass_in_flight");
    jw.Bool(migration.migration_pass_in_flight());
    jw.String("files_moved");
    jw.Uint(migration.files_moved());
    jw.String("files_total");
    jw.Uint(migration.files_total());
    // All three are 0 for a migration that moved everything it set out to, which is the normal
    // case -- don't make the reader scan past three zeroes to find that out.
    if (FLAGS_show_details || migration.files_failed() > 0) {
      jw.String("files_failed");
      jw.Uint(migration.files_failed());
    }
    if (FLAGS_show_details || migration.files_deferred() > 0) {
      jw.String("files_deferred");
      jw.Uint(migration.files_deferred());
    }
    if (FLAGS_show_details || migration.obsoleted() > 0) {
      jw.String("obsoleted");
      jw.Uint(migration.obsoleted());
    }
    if (FLAGS_show_details || migration.consecutive_failed_passes() > 0) {
      jw.String("consecutive_failed_passes");
      jw.Uint(migration.consecutive_failed_passes());
    }
    if (migration.has_last_error()) {
      jw.String("last_error");
      jw.String(migration.last_error());
    }
    jw.EndObject();
  }

  jw.String("tier_paths");
  jw.StartArray();
  for (const auto* tp : rows_to_show) {
    jw.StartObject();
    jw.String("path_id");
    jw.Uint(tp->path_id());
    jw.String("tier");
    jw.String(tp->tier());
    jw.String("sst_count");
    jw.Uint(tp->sst_count());
    jw.String("total_bytes");
    jw.Uint64(tp->total_bytes());
    if (FLAGS_show_details) {
      jw.String("path");
      jw.String(tp->path());
    }
    jw.EndObject();
  }
  jw.EndArray();

  jw.EndObject();
  std::cout << out.str() << std::endl;
  return Status::OK();
}

Status TsAdminClient::ReloadCertificates() {
  CHECK(initted_);

  ReloadCertificatesRequestPB req;
  ReloadCertificatesResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(generic_proxy_->ReloadCertificates(req, &resp, &rpc));

  return Status::OK();
}

Status TsAdminClient::RemoteBootstrap(const std::string& source_server,
                                      const std::string& tablet_id) {
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));

  ServerStatusPB source_server_status_pb;
  RETURN_NOT_OK(GetStatus(&source_server_status_pb, source_server));

  StartRemoteBootstrapRequestPB req;
  StartRemoteBootstrapResponsePB resp;
  RpcController rpc;

  HostPort host_port;
  RETURN_NOT_OK(host_port.ParseString(source_server, tserver::TabletServer::kDefaultPort));

  req.set_dest_uuid(status_pb.node_instance().permanent_uuid());
  req.set_tablet_id(tablet_id);
  req.set_caller_term(std::numeric_limits<int64_t>::max());
  req.set_bootstrap_source_peer_uuid(source_server_status_pb.node_instance().permanent_uuid());
  HostPortToPB(host_port, req.mutable_bootstrap_source_private_addr()->Add());
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK_PREPEND(cons_proxy_->StartRemoteBootstrap(req, &resp, &rpc),
                        "StartRemoteBootstrap() failed");

  if (resp.has_error()) {
    return STATUS(IOError, "Failed to start remote bootstrap: ",
                           resp.error().ShortDebugString());
  }

  std::cout << "Successfully started remote bootstrap for "
            << "tablet <" + tablet_id + ">"
            << " from server <" << source_server << ">"
            << std::endl;
  return Status::OK();
}

Status TsAdminClient::ListMasterServers() {
  CHECK(initted_);
  std::vector<MasterServerAndTypePB> master_servers;
  ListMasterServersRequestPB req;
  ListMasterServersResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->ListMasterServers(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  master_servers.assign(resp.master_server_and_type().begin(),
                          resp.master_server_and_type().end());

  std::cout << "RPC Host/Port\t\tRole" << std::endl;
  for (const auto &master_server_and_type : master_servers) {
    std::string leader_string = master_server_and_type.is_leader() ? "Leader" : "Follower";
    std::cout << master_server_and_type.master_server() << "\t\t" << leader_string << std::endl;
  }

  return Status::OK();
}

Status TsAdminClient::ClearAllMetaCachesOnServer() {
  CHECK(initted_);
  tserver::ClearAllMetaCachesOnServerRequestPB req;
  tserver::ClearAllMetaCachesOnServerResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->ClearAllMetaCachesOnServer(req, &resp, &rpc));
  return Status::OK();
}

Status TsAdminClient::ClearYCQLMetaDataCacheOnServer() {
  CHECK(initted_);
  tserver::ClearYCQLMetaDataCacheOnServerRequestPB req;
  tserver::ClearYCQLMetaDataCacheOnServerResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->ClearYCQLMetaDataCacheOnServer(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status TsAdminClient::ClearUniverseUuid() {
  CHECK(initted_);
  ClearUniverseUuidRequestPB req;
  ClearUniverseUuidResponsePB resp;
  RpcController rpc;

  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(ts_proxy_->ClearUniverseUuid(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Universe UUID cleared from Instance Metadata" << std::endl;
  return Status::OK();
}

Status TsAdminClient::ReleaseAllLocksForTxn(
    const std::string& txn_id_str, const std::string& subtxn_id) {
  SCHECK(initted_, IllegalState, "TsAdminClient not initialized");

  tserver::ReleaseObjectLockRequestPB req;
  tserver::ReleaseObjectLockResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);

  auto txn_id = VERIFY_RESULT(TransactionId::FromString(txn_id_str));
  req.set_txn_id(txn_id.data(), txn_id.size());
  if (!subtxn_id.empty()) {
    req.set_subtxn_id(stoi(subtxn_id));
  }
  RETURN_NOT_OK(ts_proxy_->ReleaseObjectLocks(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  std::cout << "Released all locks for txn id=" << txn_id
            << " subtxn=" << subtxn_id << " at tserver local object lock manager" << std::endl;
  return Status::OK();
}

Status TsAdminClient::DumpTabletData(
    const std::string& tablet_id, const std::string& dest_path, int64_t read_ht,
    uint32_t read_time_wait_ms) {
  CHECK(initted_);
  tserver::DumpTabletDataRequestPB req;
  tserver::DumpTabletDataResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_tablet_id(tablet_id);
  if (!dest_path.empty()) {
    req.set_dest_path(dest_path);
  }
  if (read_ht > 0) {
    req.set_read_ht(read_ht);
  }
  req.set_max_wait_ms(read_time_wait_ms);
  RETURN_NOT_OK(ts_proxy_->DumpTabletData(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  if (!dest_path.empty()) {
    std::cout << "Successfully dumped tablet data for tablet " << tablet_id << " to " << dest_path
              << std::endl;
  }
  std::cout << "Row count: " << resp.row_count() << std::endl;
  std::cout << "XOR hash: " << resp.xor_hash() << std::endl;
  // Which scheme this tserver hashed under. Two tservers' hashes are comparable only when this
  // agrees; a server too old to report one shows 0.
  std::cout << "Hash scheme version: " << resp.hash_scheme_version() << std::endl;
  return Status::OK();
}

Status TsAdminClient::CdcReleaseBarriersOnTablet(const TabletId& tablet_id) {
  CHECK(initted_);
  ServerStatusPB status_pb;
  RETURN_NOT_OK(GetStatus(&status_pb));
  const auto& peer_uuid = status_pb.node_instance().permanent_uuid();

  UpdateCdcReplicatedIndexRequestPB req;
  UpdateCdcReplicatedIndexResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);

  req.add_tablet_ids(tablet_id);
  req.add_replicated_indices(std::numeric_limits<int64_t>::max());
  req.add_replicated_terms(std::numeric_limits<int64_t>::max());
  OpId::Max().ToPB(req.add_cdc_sdk_consumed_ops());
  req.add_cdc_sdk_ops_expiration_ms(0);
  req.add_cdc_sdk_safe_times(HybridTime::kInvalid.ToUint64());
  req.set_initial_retention_barrier(false);

  RETURN_NOT_OK_PREPEND(
      cdc_proxy_->UpdateCdcReplicatedIndex(req, &resp, &rpc),
      "CdcReleaseBarriersOnTablet() failed");
  if (resp.has_error()) {
    auto status = StatusFromPB(resp.error().status());
    std::cout << "Failed to release CDC retention barriers on tablet: " << tablet_id
              << " at peer: " << peer_uuid << ". Reason: " << status.ToString() << std::endl;
    return status;
  }

  std::cout << "Successfully released CDC retention barriers on tablet: " << tablet_id
            << " at peer: " << peer_uuid << "." << std::endl;
  return Status::OK();
}

namespace {

void SetUsage(const char* argv0) {
  std::ostringstream str;

  str << argv0 << " [--server_address=<addr>] [--certs_dir_name=<dir>]"
      << " [--client_node_name=<name>] <operation> <flags>\n"
      << "<operation> must be one of:\n"
      << "  " << kListTabletsOp << "\n"
      << "  " << kAreTabletsRunningOp << "\n"
      << "  " << kIsServerReadyOp << "\n"
      << "  " << kSetFlagOp << " [-force] [-novalidate] <flag> <value>\n"
      << "  " << kValidateFlagValueOp << " <flag> <value>\n"
      << "  " << kRefreshFlagsOp << "\n"
      << "  " << kTabletStateOp << " <tablet_id>\n"
      << "  " << kDeleteTabletOp << " [-force] <tablet_id> <reason string>\n"
      << "  " << kUnsafeConfigChange << " <tablet_id> <peer1> [<peer2>...]\n"
      << "  " << kCurrentHybridTime << "\n"
      << "  " << kStatus << "\n"
      << "  " << kCountIntents << "\n"
      << "  " << kFlushTabletOp << " <tablet_id>\n"
      << "  " << kGetSplitKeyOp << " <tablet_id> [<split_factor>]\n"
      << "  " << kFlushAllTabletsOp << "\n"
      << "  " << kFlushVectorIndexOp << " <tablet_id> [<vector_index_id1> <vector_index_id2> ...]\n"
      << "  " << kCompactTabletOp << " <tablet_id> [-exclude-vector-indexes]\n"
      << "  " << kCompactAllTabletsOp << " [-exclude-vector-indexes]\n"
      << "  " << kAlterTabletTierOp << " <tablet_id> <target_tier>\n"
      << "  " << kGetTabletTierInfoOp << " <tablet_id> [-show_details]\n"
      << "  " << kCompactVectorIndexOp
      << " <tablet_id> [<vector_index_id1> <vector_index_id2> ...]\n"
      << "  " << kVerifyTabletOp
      << " <tablet_id> <number of indexes> <index list> <start_key> <number of rows>\n"
      << "  " << kVerifyVectorIndexesOp
      << " [<tablet_id> [<vector_index_id1> <vector_index_id2> ...]]\n"
      << "  " << kReloadCertificatesOp << "\n"
      << "  " << kRemoteBootstrapOp << " <server address to bootstrap from> <tablet_id>\n"
      << "  " << kListMasterServersOp << "\n"
      << "  " << kClearAllMetaCachesOnServerOp << "\n"
      << "  " << kClearUniverseUuidOp << "\n"
      << "  " << kClearYCQLMetaDataCacheOnServerOp << "\n"
      << "  " << kReleaseAllLocksForTxnOp << " <txn id> [subtxn id]\n"
      << "  " << kDumpTabletDataOp
      << " <tablet_id> (<dest_path> | HASH_ONLY) [read_ht] [-read_time_wait_ms <ms>]\n"
      << "  " << kCdcReleaseBarriersOnTabletOp << " <tablet_id>\n";
  google::SetUsageMessage(str.str());
}

std::string GetOp(int argc, char** argv) {
  if (argc < 2) {
    google::ShowUsageWithFlagsRestrict(argv[0], __FILE__);
    exit(1);
  }

  return argv[1];
}

} // anonymous namespace

static int TsCliMain(int argc, char** argv) {
  FLAGS_logtostderr = 1;
  FLAGS_minloglevel = 2;
  SetUsage(argv[0]);
  ParseCommandLineFlags(&argc, &argv, true);
  InitGoogleLoggingSafe(argv[0]);
  const std::string addr = FLAGS_server_address;

  std::string op = GetOp(argc, argv);

  TsAdminClient client(addr, FLAGS_timeout_ms);

  RETURN_NOT_OK_PREPEND_FROM_MAIN(client.Init(),
                                  "Unable to establish connection to " + addr);

  // TODO add other operations here...
  if (op == kListTabletsOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    std::vector<StatusAndSchemaPB> tablets;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.ListTablets(&tablets),
                                    "Unable to list tablets on " + addr);
    for (const StatusAndSchemaPB& status_and_schema : tablets) {
      Schema schema;
      RETURN_NOT_OK_PREPEND_FROM_MAIN(SchemaFromPB(status_and_schema.schema(), &schema),
                                      "Unable to deserialize schema from " + addr);
      dockv::PartitionSchema partition_schema;
      RETURN_NOT_OK_PREPEND_FROM_MAIN(
          dockv::PartitionSchema::FromPB(
              status_and_schema.partition_schema(), schema, &partition_schema),
          "Unable to deserialize partition schema from " + addr);


      TabletStatusPB ts = status_and_schema.tablet_status();

      dockv::Partition partition;
      dockv::Partition::FromPB(ts.partition(), &partition);

      std::string state = tablet::RaftGroupStatePB_Name(ts.state());
      std::cout << "Tablet id: " << ts.tablet_id() << std::endl;
      std::cout << "State: " << state << std::endl;
      std::cout << "Table name: " << ts.table_name() << std::endl;
      std::cout << "Partition: " << partition_schema.PartitionDebugString(partition, schema)
                << std::endl;
      std::cout << "Schema: " << schema.ToString() << std::endl;
    }
  } else if (op == kVerifyTabletOp) {
    std::string tablet_id = argv[2];
    int num_indexes = std::stoi(argv[3]);
    std::vector<std::string> index_ids;
    for (int i = 0; i < num_indexes; i++) {
      index_ids.push_back(argv[4 + i]);
    }
    std::string start_key = argv[num_indexes + 4];
    int num_rows = std::stoi(argv[num_indexes + 5]);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.VerifyTablet(tablet_id, index_ids, start_key, num_rows),
        "Unable to verify tablet " + tablet_id);

  } else if (op == kAreTabletsRunningOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    std::vector<StatusAndSchemaPB> tablets;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.ListTablets(&tablets),
                                    "Unable to list tablets on " + addr);
    bool all_running = true;
    for (const StatusAndSchemaPB& status_and_schema : tablets) {
      TabletStatusPB ts = status_and_schema.tablet_status();
      if (ts.state() != tablet::RUNNING) {
        std::cout << "Tablet id: " << ts.tablet_id() << " is "
                  << tablet::RaftGroupStatePB_Name(ts.state()) << std::endl;
        all_running = false;
      }
    }

    if (all_running) {
      std::cout << "All tablets are running" << std::endl;
    } else {
      std::cout << "Not all tablets are running" << std::endl;
      return 1;
    }
  } else if (op == kIsServerReadyOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    int64_t unbootstrapped_tablets;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.GetNumUnbootstrappedTablets(&unbootstrapped_tablets), "Unable to read server state");

    if (unbootstrapped_tablets > 0) {
      std::cout << "Tablet server is not ready" << std::endl;
      return 1;
    } else {
      std::cout << "Tablet server is ready" << std::endl;
    }
  } else if (op == kSetFlagOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);

    if (FLAGS_flag_validate) {
      auto s = client.ValidateFlagValue(argv[2], argv[3]);
      if (!s.ok()) {
        std::cerr << "Flag not set, validation failed: " << s.message().ToBuffer() << std::endl;
        std::cerr << "Use --flag_validate=false to skip validation and set the flag anyway."
                  << std::endl;
        return 1;
      }
    }

    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.SetFlag(argv[2], argv[3], FLAGS_force),
                                    "Unable to set flag");

  } else if (op == kValidateFlagValueOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.ValidateFlagValue(argv[2], argv[3]), "Invalid flag value");
    std::cout << "Flag value is valid" << std::endl;

  } else if (op == kRefreshFlagsOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.RefreshFlags(),
        "Unable to refresh flags");
  } else if (op == kTabletStateOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);

    std::string tablet_id = argv[2];
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.PrintConsensusState(tablet_id), "Unable to print tablet state");
  } else if (op == kDeleteTabletOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);

    std::string tablet_id = argv[2];
    std::string reason = argv[3];
    tablet::TabletDataState state = FLAGS_force ? tablet::TABLET_DATA_DELETED :
                                                  tablet::TABLET_DATA_TOMBSTONED;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.DeleteTablet(tablet_id, reason, state),
                                    "Unable to delete tablet");
  } else if (op == kUnsafeConfigChange) {
    if (argc < 4) {
      CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);
    }

    std::string tablet_id = argv[2];
    std::vector<std::string> peers;
    for (int i = 3; i < argc; i++) {
      peers.push_back(argv[i]);
    }

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.UnsafeConfigChange(tablet_id, peers), "Unable to change config unsafely.");
  } else if (op == kCurrentHybridTime) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    uint64_t hybrid_time;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.CurrentHybridTime(&hybrid_time),
                                    "Unable to get hybrid_time");
    std::cout << hybrid_time << std::endl;
  } else if (op == kStatus) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    ServerStatusPB status;
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.GetStatus(&status),
                                    "Unable to get status");
    std::cout << status.DebugString() << std::endl;
  } else if (op == kCountIntents) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);
    int64_t num_intents = 0;

    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.CountIntents(&num_intents),
                                    "Unable to count intents");

    std::cout << num_intents << std::endl;
  } else if (op == kCompactTabletOp || op == kFlushTabletOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);

    std::string tablet_id = argv[2];
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.FlushOrCompactTablets(op == kCompactTabletOp, tablet_id),
        "Unable to flush or compact tablet");
  } else if (op == kGetSplitKeyOp) {
    if (argc < 3) {
      CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);
    }

    std::string tablet_id = argv[2];
    int split_factor = 2;
    if (argc > 3) {
      auto parsed_split_factor = CheckedStoi(argv[3]);
      RETURN_NOT_OK_PREPEND_FROM_MAIN(
          ResultToStatus(parsed_split_factor), "Invalid split_factor");
      split_factor = *parsed_split_factor;
    }
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.GetSplitKey(tablet_id, split_factor), "Unable to get split key for tablet");
  } else if (op == kAlterTabletTierOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);

    std::string tablet_id = argv[2];
    std::string target_tier = argv[3];
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.AlterTabletTier(tablet_id, target_tier),
        "Unable to alter tablet tier");
  } else if (op == kGetTabletTierInfoOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);

    std::string tablet_id = argv[2];
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.GetTabletTierInfo(tablet_id),
        "Unable to get tablet tier info");
  } else if (op == kCompactAllTabletsOp || op == kFlushAllTabletsOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.FlushOrCompactTablets(op == kCompactAllTabletsOp, /*tablet_id = */ {}),
        "Unable to flush or compact all tablets");
  } else if (op == kCompactVectorIndexOp || op == kFlushVectorIndexOp) {
    if (argc < 3) {
      CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);
    }

    TableId tablet_id = argv[2];
    TableIds vector_index_ids;
    for (int i = 3; i < argc; i++) {
      vector_index_ids.push_back(argv[i]);
    }
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.FlushOrCompactVectorIndex(
        op == kCompactVectorIndexOp , tablet_id, vector_index_ids),
        "Unable to flush or compact vector index");
  } else if (op == kVerifyVectorIndexesOp) {
    TabletId tablet_id = argc > 2 ? argv[2] : "";
    TableIds vector_index_ids;
    for (int i = 3; i < argc; i++) {
      vector_index_ids.push_back(argv[i]);
    }
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.VerifyVectorIndexes(tablet_id, vector_index_ids),
                                    "Vector index verification failed");
  } else if (op == kReloadCertificatesOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.ReloadCertificates(),
                                    "Unable to reload TLS certificates");
  } else if (op == kRemoteBootstrapOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);

    std::string target_server = argv[2];
    std::string tablet_id = argv[3];
    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.RemoteBootstrap(target_server, tablet_id),
                                    "Unable to run remote bootstrap");
  } else if (op == kListMasterServersOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(client.ListMasterServers(),
                                    "Unable to list master servers on " + addr);
  } else if (op == kClearAllMetaCachesOnServerOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.ClearAllMetaCachesOnServer(),
        "Unable to clear the meta-cache on tablet server with address " + addr);
  } else if (op == kClearUniverseUuidOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.ClearUniverseUuid(), "Unable to clear universe uuid on " + addr);
  } else if (op == kClearYCQLMetaDataCacheOnServerOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 2);
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.ClearYCQLMetaDataCacheOnServer(),
        "Unable to clear the YCQL metadata-cache on tablet server with address " + addr);
  } else if (op == kReleaseAllLocksForTxnOp) {
    if (argc < 3) {
      CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);
    }
    std::string subtxn = argc > 3 ? argv[3] : "";
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.ReleaseAllLocksForTxn(argv[2], subtxn),
        "Unable to release all locks for given transaction");
  } else if (op == kDumpTabletDataOp) {
    if (argc < 4) {
      CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 4);
    }
    int64_t read_ht = -1;
    if (argc > 4) {
      read_ht = std::stoll(argv[4]);
    }
    std::string dest_path = argv[3];
    if (dest_path == "HASH_ONLY") {
      dest_path = "";
    }
    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.DumpTabletData(argv[2], dest_path, read_ht, FLAGS_read_time_wait_ms),
        "Unable to dump tablet data");
  } else if (op == kCdcReleaseBarriersOnTabletOp) {
    CHECK_ARGC_OR_RETURN_WITH_USAGE(op, 3);

    RETURN_NOT_OK_PREPEND_FROM_MAIN(
        client.CdcReleaseBarriersOnTablet(argv[2]),
        "Unable to release CDC retention barriers on tablet");
  } else {
    std::cerr << "Invalid operation: " << op << std::endl;
    google::ShowUsageWithFlagsRestrict(argv[0], __FILE__);
    return 2;
  }

  return 0;
}

} // namespace tools
} // namespace yb

int main(int argc, char** argv) {
  return yb::tools::TsCliMain(argc, argv);
}
