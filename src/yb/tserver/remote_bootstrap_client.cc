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

#include "yb/tserver/remote_bootstrap_client.h"

#include "yb/qlexpr/index.h"
#include "yb/common/schema_pbutil.h"

#include "yb/ash/wait_state.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_util.h"
#include "yb/consensus/log.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/retryable_requests.h"

#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/docdb_util.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/walltime.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/tcp_stream.h"

#include "yb/tablet/tablet.pb.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_bootstrap_state_manager.h"
#include "yb/tablet/tablet_metadata.h"

#include "yb/tserver/remote_bootstrap.pb.h"
#include "yb/tserver/remote_bootstrap.proxy.h"
#include "yb/tserver/remote_bootstrap_snapshots.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/debug-util.h"
#include "yb/util/env.h"
#include "yb/util/env_util.h"
#include "yb/util/fault_injection.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

using namespace yb::size_literals;

DECLARE_bool(enable_tiered_storage);
DECLARE_int32(remote_bootstrap_begin_session_timeout_ms);

DECLARE_int32(remote_bootstrap_end_session_timeout_sec);

DEFINE_RUNTIME_bool(remote_bootstrap_save_downloaded_metadata, false,
    "Save copies of the downloaded remote bootstrap files for debugging purposes. "
    "Note: This is only intended for debugging and should not be normally used!");
TAG_FLAG(remote_bootstrap_save_downloaded_metadata, advanced);
TAG_FLAG(remote_bootstrap_save_downloaded_metadata, hidden);

DEFINE_RUNTIME_int32(committed_config_change_role_timeout_sec, 30,
             "Number of seconds to wait for the CHANGE_ROLE to be in the committed config before "
             "timing out. ");
TAG_FLAG(committed_config_change_role_timeout_sec, hidden);

DEFINE_RUNTIME_double(rbs_data_size_to_disk_space_ratio_threshold, 0.9,
    "In client side of a remote bootstrap session, if the ratio of total rocksdb file size to "
    "available disk space is more than the value, the remote bootstrap request will be rejected."
    "Normally the value must be a positive number within the range (0, 1]. O means disable disk "
    "space check.");
TAG_FLAG(rbs_data_size_to_disk_space_ratio_threshold, hidden);

DEFINE_RUNTIME_bool(remote_bootstrap_skip_sst_compression, true,
    "Whether to skip compressing SST files (which are already compressed by Snappy when they are "
    "written) during remote bootstrap.");

DEFINE_test_flag(double, fault_crash_bootstrap_client_before_changing_role, 0.0,
                 "The remote bootstrap client will crash before closing the session with the "
                 "leader. Because the session won't be closed successfully, the leader won't issue "
                 "a ChangeConfig request to change this tserver role *(from PRE_VOTER or "
                 "PRE_OBSERVER to VOTER or OBSERVER respectively).");

DEFINE_test_flag(int32, simulate_long_remote_bootstrap_sec, 0,
                 "The remote bootstrap client will take at least this number of seconds to finish. "
                 "We use this for testing a scenario where a remote bootstrap takes longer than "
                 "follower_unavailable_considered_failed_sec seconds.");

DEFINE_test_flag(bool, download_partial_wal_segments, false, "");
DEFINE_test_flag(bool, pause_rbs_before_download_wal, false, "Pause RBS before downloading WAL.");

DECLARE_int32(bytes_remote_bootstrap_durable_write_mb);

DECLARE_bool(enable_flush_retryable_requests);

namespace yb {
namespace tserver {

using consensus::ConsensusMetadata;
using consensus::PeerMemberType;
using consensus::RaftConfigPB;
using env_util::CopyFile;
using std::shared_ptr;
using std::string;
using std::vector;
using std::min;
using tablet::TabletDataState;
using tablet::TabletDataState_Name;
using tablet::RaftGroupMetadata;
using tablet::RaftGroupMetadataPtr;
using tablet::TabletStatusListener;

namespace {

// A private copy keeps the source's data but none of the source's snapshot, restore in progress,
// CDC or xCluster state: none of it applies to a tablet the source's master does not know about.
// The restoration hybrid time is kept, so the copy ignores the transactions a completed restore
// made the source ignore.
void ResetPrivateCopySuperBlock(tablet::RaftGroupReplicaSuperBlockPB* superblock) {
  superblock->clear_active_restorations();
  auto* kv_store = superblock->mutable_kv_store();
  kv_store->clear_snapshot_schedules();
  for (auto& table : *kv_store->mutable_tables()) {
    table.set_wal_retention_secs(0);
    table.clear_cdcsdk_schema_version_boundaries();
  }
  superblock->clear_cdc_min_replicated_index();
  superblock->clear_cdc_sdk_min_checkpoint_op_id();
  superblock->clear_cdc_sdk_safe_time();
  superblock->clear_is_under_cdc_sdk_replication();
  superblock->clear_is_under_xcluster_replication();
  superblock->clear_hosted_stateful_services();
}

}  // namespace

RemoteBootstrapClient::RemoteBootstrapClient(
    const TabletId& tablet_id, FsManager* fs_manager, std::function<bool()> is_cancelled)
    : RemoteClientBase(tablet_id, fs_manager, std::move(is_cancelled)) {
  AddComponent<RemoteBootstrapSnapshotsComponent>();
}

RemoteBootstrapClient::~RemoteBootstrapClient() {}

Status RemoteBootstrapClient::SetTabletToReplace(const RaftGroupMetadataPtr& meta,
                                                 int64_t caller_term) {
  CHECK_EQ(tablet_id_, meta->raft_group_id());
  TabletDataState data_state = meta->tablet_data_state();
  if (data_state != tablet::TABLET_DATA_TOMBSTONED) {
    return STATUS(IllegalState, Format("Tablet $0 not in tombstoned state: $1 ($2)",
                                       tablet_id_,
                                       TabletDataState_Name(data_state),
                                       data_state));
  }

  replace_tombstoned_tablet_ = true;
  meta_ = meta;

  int64_t last_logged_term = meta->tombstone_last_logged_opid().term;
  if (last_logged_term > caller_term) {
    return STATUS(InvalidArgument,
        Format("Leader has term $0 but the last log entry written by the tombstoned replica "
               "for tablet $1 has higher term $2. Refusing remote bootstrap from leader",
               caller_term, tablet_id_, last_logged_term));
  }

  // Load the old consensus metadata, if it exists.
  std::unique_ptr<ConsensusMetadata> cmeta;
  Status s = ConsensusMetadata::Load(
      &fs_manager(), tablet_id_, permanent_uuid(), &cmeta);
  if (s.IsNotFound()) {
    // The consensus metadata was not written to disk, possibly due to a failed
    // remote bootstrap.
    return Status::OK();
  }
  RETURN_NOT_OK(s);
  cmeta_ = std::move(cmeta);
  return Status::OK();
}

void RemoteBootstrapClient::SetPrivateCopyOfSourceTablet(
    const TabletId& source_tablet_id, const consensus::RaftPeerPB& local_peer_pb) {
  CHECK(!started_);
  source_tablet_id_ = source_tablet_id;
  single_peer_config_ = local_peer_pb;
}

Status RemoteBootstrapClient::Start(const string& bootstrap_peer_uuid,
                                    rpc::ProxyCache* proxy_cache,
                                    const HostPort& bootstrap_peer_addr,
                                    const ServerRegistrationPB& tablet_leader_conn_info,
                                    const OpId& pending_config_op_id_from_rbs,
                                    RaftGroupMetadataPtr* meta,
                                    TSTabletManager* ts_manager) {
  CHECK(!started_);
  start_time_micros_ = GetCurrentTimeMicros();
  bootstrap_source_uuid_ = bootstrap_peer_uuid;
  pending_config_op_id_from_rbs_ = pending_config_op_id_from_rbs;

  // Set up RPC proxies for the RemoteBootstrapService. The uncompressed proxy is used to download
  // SST files (which are already Snappy compressed). The other files use the compressed proxy.
  proxy_.reset(new RemoteBootstrapServiceProxy(proxy_cache, bootstrap_peer_addr));
  uncompressed_proxy_.reset(new RemoteBootstrapServiceProxy(
      proxy_cache, bootstrap_peer_addr, &proxy_cache->GetContext()->UncompressedProtocol()));

  auto rbs_source_role = "LEADER";
  BeginRemoteBootstrapSessionRequestPB req;
  req.set_requestor_uuid(permanent_uuid());
  req.set_tablet_id(source_tablet_id_.empty() ? tablet_id_ : source_tablet_id_);

  if (tablet_leader_conn_info.has_cloud_info()) {
    // If tablet_leader_conn_info is populated, propagate it to the RBS source (which is a follower
    // in this case) as it will have to request the leader peer to anchor its logs.
    *req.mutable_tablet_leader_conn_info() = tablet_leader_conn_info;
    rbs_source_role = "FOLLOWER";
  }
  LOG_WITH_PREFIX(INFO) << "Beginning remote bootstrap session from peer " << bootstrap_peer_uuid
                        << " [" << rbs_source_role << "] at " << bootstrap_peer_addr.ToString();

  rpc::RpcController controller;
  controller.set_timeout(MonoDelta::FromMilliseconds(
      FLAGS_remote_bootstrap_begin_session_timeout_ms));

  // Begin the remote bootstrap session with the remote peer.
  BeginRemoteBootstrapSessionResponsePB resp;
  Status status;
  {
    SCOPED_WAIT_STATUS(RemoteBootstrap_StartRemoteSession);
    status =
        UnwindRemoteError(proxy_->BeginRemoteBootstrapSession(req, &resp, &controller), controller);
  }

  if (!status.ok()) {
    status = status.CloneAndPrepend(
        Format("Unable to begin remote bootstrap session $0", resp.session_id()));
    LOG_WITH_PREFIX(WARNING) << status;
    return status;
  }
  Started();

  download_retryable_requests_ = FLAGS_enable_flush_retryable_requests &&
      resp.has_retryable_requests_file_flushed() && resp.retryable_requests_file_flushed();

  remote_tablet_data_state_ = resp.superblock().tablet_data_state();
  if (!CanServeTabletData(remote_tablet_data_state_)) {
    Status s = STATUS(IllegalState, "Remote peer (" + bootstrap_peer_uuid + ")" +
                                    " is currently remotely bootstrapping itself!",
                                    resp.superblock().ShortDebugString());
    LOG_WITH_PREFIX(WARNING) << s.ToString();
    return s;
  }

  YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 30, 1)
      << "Received superblock: " << resp.superblock().ShortDebugString();
  RETURN_NOT_OK(MigrateSuperblock(resp.mutable_superblock()));

  if (!source_tablet_id_.empty()) {
    // The superblock names the source's tablet id. RaftGroupMetadata::LoadFromSuperBlock rejects a
    // superblock whose id differs from the metadata's, so rewrite it to the local id before it is
    // ever loaded or persisted. The KV-store id follows the tablet id for the same reason.
    resp.mutable_superblock()->set_raft_group_id(tablet_id_);
    resp.mutable_superblock()->mutable_kv_store()->set_kv_store_id(tablet_id_);
    ResetPrivateCopySuperBlock(resp.mutable_superblock());
  }

  auto* kv_store = resp.mutable_superblock()->mutable_kv_store();
  const TableId table_id = resp.superblock().primary_table_id();
  const bool colocated = resp.superblock().colocated();
  auto& hosted_stateful_services = resp.superblock().hosted_stateful_services();
  std::unordered_set<StatefulServiceKind> hosted_services;
  hosted_services.reserve(hosted_stateful_services.size());
  for (auto& service_kind : hosted_stateful_services) {
    SCHECK(
        StatefulServiceKind_IsValid(service_kind), InvalidArgument,
        Format("Invalid stateful service kind: $0", service_kind));
    hosted_services.insert((StatefulServiceKind)service_kind);
  }

  const tablet::TableInfoPB* table_ptr = nullptr;
  for (auto& table_pb : kv_store->tables()) {
    if (table_pb.table_id() == table_id) {
      table_ptr = &table_pb;
      break;
    }
  }
  if (!table_ptr) {
    return STATUS(InvalidArgument, Format(
        "Tablet $0: Superblock's KV-store doesn't contain primary table $1", tablet_id_,
        table_id));
  }
  const auto& table = *table_ptr;

  downloader_.Start(
      FetchDataFunctionCreator(proxy_),
      resp.session_id(),
      MonoDelta::FromMilliseconds(resp.session_idle_timeout_millis()),
      FetchDataFunctionCreator(uncompressed_proxy_));

  superblock_.reset(resp.release_superblock());

  // Clear fields rocksdb_dir and wal_dir so we get an error if we try to use them without setting
  // them to the right path.
  kv_store->clear_rocksdb_dir();
  superblock_->clear_wal_dir();
  // Tiered storage: drop the source node's tier_paths since they describe the source's disk layout,
  // not ours. This node's tier_paths (all local disks) are set on meta_ by CreateNew/BuildTierPaths
  // below and re-applied to the persisted superblock in FetchAll(). RBS downloads all SSTs into the
  // local home dir (path_id 0); a subsequent tier reconcile can migrate them later.
  kv_store->clear_tier_paths();
  // target_storage_tier (e.g. "ssd"/"hdd") is intentionally left as-is; still applies on this new
  // replica. target_tier_path_id must be cleared. TSTabletManager will re-resolve it the first time
  // this tablet is opened (via ResolveTargetTierPathId), since RBS always lands data on path_id 0.
  // With tiered storage disabled this node writes no tier intent, same as CreateTablet.
  kv_store->clear_target_tier_path_id();
  if (!FLAGS_enable_tiered_storage && kv_store->has_target_storage_tier()) {
    LOG_WITH_PREFIX(WARNING) << "Ignoring target storage tier \"" << kv_store->target_storage_tier()
                             << "\" of the source replica because tiered storage is disabled "
                             << "(--enable_tiered_storage=false)";
    kv_store->clear_target_storage_tier();
  }

  superblock_->set_tablet_data_state(tablet::TABLET_DATA_COPYING);
  wal_seqnos_.assign(resp.deprecated_wal_segment_seqnos().begin(),
                     resp.deprecated_wal_segment_seqnos().end());
  if (resp.has_first_wal_segment_seqno()) {
    first_wal_seqno_ = resp.first_wal_segment_seqno();
  } else {
    first_wal_seqno_ = 0;
  }
  if (resp.has_quiescent_marker()) {
    quiescent_marker_ = resp.quiescent_marker();
  } else {
    quiescent_marker_.reset();
  }
  remote_committed_cstate_.reset(resp.release_initial_committed_cstate());

  Schema schema;
  RETURN_NOT_OK_PREPEND(SchemaFromPB(
      table.schema(), &schema), "Cannot deserialize schema from remote superblock");
  string data_root_dir;
  string wal_root_dir;
  if (replace_tombstoned_tablet_) {
    // Also validate the term of the bootstrap source peer, in case they are
    // different. This is a sanity check that protects us in case a bug or
    // misconfiguration causes us to attempt to bootstrap from an out-of-date
    // source peer, even after passing the term check from the caller in
    // SetTabletToReplace().
    int64_t last_logged_term = meta_->tombstone_last_logged_opid().term;
    if (last_logged_term > remote_committed_cstate_->current_term()) {
      return STATUS(InvalidArgument,
          Format("Tablet $0: Bootstrap source has term $1 but "
                 "tombstoned replica has last-logged opid with higher term $2. "
                  "Refusing remote bootstrap from source peer $3",
                  tablet_id_,
                  remote_committed_cstate_->current_term(),
                  last_logged_term,
                  bootstrap_peer_uuid));
    }
    // Replace rocksdb_dir in the received superblock with our rocksdb_dir.
    kv_store->set_rocksdb_dir(meta_->rocksdb_dir());

    // Replace wal_dir in the received superblock with our assigned wal_dir.
    superblock_->set_wal_dir(meta_->wal_dir());

    RETURN_NOT_OK(CheckDiskSpace(*superblock_, meta_->data_root_dir(), meta_->wal_root_dir()));

    // This will flush to disk, but we set the data state to COPYING above.
    RETURN_NOT_OK_PREPEND(meta_->ReplaceSuperBlock(*superblock_),
                          "Remote bootstrap unable to replace superblock on tablet " +
                          tablet_id_);
    // Update the directory assignment mapping.
    data_root_dir = meta_->data_root_dir();
    wal_root_dir = meta_->wal_root_dir();
    if (ts_manager != nullptr) {
      ts_manager->RegisterDataAndWalDir(&fs_manager(),
                                        table_id,
                                        meta_->raft_group_id(),
                                        data_root_dir,
                                        wal_root_dir);
    }
  } else {
    dockv::Partition partition;
    dockv::Partition::FromPB(superblock_->partition(), &partition);
    dockv::PartitionSchema partition_schema;
    RETURN_NOT_OK(dockv::PartitionSchema::FromPB(
        table.partition_schema(), schema, &partition_schema));
    // Create the superblock on disk.
    if (ts_manager != nullptr) {
      ts_manager->GetAndRegisterDataAndWalDir(&fs_manager(),
                                              table_id,
                                              tablet_id_,
                                              &data_root_dir,
                                              &wal_root_dir);
    }
    auto table_info = std::make_shared<tablet::TableInfo>(
        consensus::MakeTabletLogPrefix(tablet_id_, fs_manager().uuid()),
        tablet::Primary::kTrue, table_id, table.namespace_name(), table.namespace_id(),
        table.table_name(),
        table.table_type(), schema, qlexpr::IndexMap(table.indexes()),
        table.has_index_info()
            ? std::make_optional<qlexpr::IndexInfo>(
                  table.index_info(), HybridTime::FromPB(table.hybrid_time()))
            : std::nullopt,
        table.schema_version(), partition_schema, OpId::FromPB(table.op_id()),
        HybridTime::FromPB(table.hybrid_time()),
        table.pg_table_id(), tablet::SkipTableTombstoneCheck(table.skip_table_tombstone_check()));
    fs_manager().SetTabletPathByDataPath(tablet_id_, data_root_dir);

    auto tablet_assigned_root_data_dir = VERIFY_RESULT(fs_manager().GetTabletPath(tablet_id_));
    auto status = CheckDiskSpace(*superblock_, tablet_assigned_root_data_dir, wal_root_dir);
    if (!status.ok()) {
      if (ts_manager) {
        ts_manager->UnregisterDataWalDir(table_id, tablet_id_, data_root_dir, wal_root_dir);
      }
      return status;
    }

    auto create_result = RaftGroupMetadata::CreateNew(
        tablet::RaftGroupMetadataData{
            .fs_manager = &fs_manager(),
            .table_info = table_info,
            .raft_group_id = tablet_id_,
            .partition = partition,
            .tablet_data_state = tablet::TABLET_DATA_COPYING,
            .colocated = colocated,
            .snapshot_schedules = {},
            .hosted_services = hosted_services,
            .target_storage_tier = kv_store->target_storage_tier(),
        },
        data_root_dir, wal_root_dir);
    if (ts_manager != nullptr && !create_result.ok()) {
      ts_manager->UnregisterDataWalDir(table_id, tablet_id_, data_root_dir, wal_root_dir);
    }
    RETURN_NOT_OK(create_result);
    meta_ = std::move(*create_result);

    vector<DeletedColumn> deleted_cols;
    for (const DeletedColumnPB& col_pb : table.deleted_cols()) {
      DeletedColumn col;
      RETURN_NOT_OK(DeletedColumn::FromPB(col_pb, &col));
      deleted_cols.push_back(col);
    }
    // OpId::Invalid() is used to indicate the callee to not
    // set last_applied_change_metadata_op_id field of tablet metadata.
    meta_->SetSchema(schema,
                     qlexpr::IndexMap(table.indexes()),
                     deleted_cols,
                     table.schema_version(),
                     OpId::Invalid());

    // Replace rocksdb_dir in the received superblock with our rocksdb_dir.
    kv_store->set_rocksdb_dir(meta_->rocksdb_dir());

    // Replace wal_dir in the received superblock with our assigned wal_dir.
    superblock_->set_wal_dir(meta_->wal_dir());
  }

  LOG_WITH_PREFIX(INFO) << "Received superblock: " << AsString(*superblock_);
  if (first_wal_seqno_) {
    LOG_WITH_PREFIX(INFO) << "First WAL segment: " << first_wal_seqno_;
  } else {
    LOG_WITH_PREFIX(INFO) << "Log files: " << AsString(wal_seqnos_);
  }
  LOG_WITH_PREFIX(INFO) << "Began remote bootstrap session " << session_id()
                        << " [Bootstrapping from " << rbs_source_role << "]";

  if (meta) {
    *meta = meta_;
  }
  return Status::OK();
}

Status RemoteBootstrapClient::FetchAll(TabletStatusListener* status_listener) {
  CHECK(started_);
  status_listener_ = CHECK_NOTNULL(status_listener);

  VLOG_WITH_PREFIX(2) << "Fetching table_type: " << TableType_Name(meta_->table_type());

  new_superblock_ = *superblock_;
  // Replace rocksdb_dir with our rocksdb_dir
  auto* new_kv_store = new_superblock_.mutable_kv_store();
  new_kv_store->set_rocksdb_dir(meta_->rocksdb_dir());

  // Tiered storage: the source node's tier_paths were cleared in Start() because they describe the
  // source's disk layout. Persist THIS node's tier_paths here (populated by CreateNew via
  // BuildTierPaths, or inherited from the tombstoned replica) so the on-disk superblock matches the
  // in-memory metadata. Without this, ReplaceSuperBlock() below writes new_superblock_ verbatim to
  // disk (with no tier_paths), leaving the on-disk superblock diverged from meta_ until a restart
  // re-migrates it.
  new_kv_store->clear_tier_paths();
  for (const auto& tp : meta_->tier_paths()) {
    auto* tppb = new_kv_store->add_tier_paths();
    tppb->set_path_id(tp.path_id);
    tppb->set_tier(tp.tier);
    tppb->set_path(tp.path);
  }

  auto scope_exit = ScopeExit([this] { status_listener_->ClearRbsProgressInfo(); });
  status_listener_->SetInitialRbsProgressInfo(
      bootstrap_source_uuid_, GetTotalDataSizeBytes(new_superblock_), start_time_micros_);
  RETURN_NOT_OK(DownloadRocksDBFiles());
  status_listener_->SetSstDownloadDone();
  TEST_PAUSE_IF_FLAG_WITH_PREFIX(
      TEST_pause_rbs_before_download_wal, LogPrefix() + tablet_id_ + ": ");
  RETURN_NOT_OK(DownloadWALs());
  if (download_retryable_requests_) {
    RETURN_NOT_OK(DownloadTabletBootstrapStateFile());
  }
  for (const auto& component : components_) {
    RETURN_NOT_OK(component->Download());
  }

  // We sleep here to simulate the transfer of very large files.
  if (PREDICT_FALSE(FLAGS_TEST_simulate_long_remote_bootstrap_sec > 0)) {
    LOG_WITH_PREFIX(INFO) << "Sleeping " << FLAGS_TEST_simulate_long_remote_bootstrap_sec
                          << " seconds to simulate the transfer of very large files";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_simulate_long_remote_bootstrap_sec));
  }
  return Status::OK();
}

Status RemoteBootstrapClient::Finish() {
  CHECK(meta_);
  CHECK(started_);

  CHECK(downloaded_wal_);
  CHECK(downloaded_rocksdb_files_) << "files not downloaded";

  RETURN_NOT_OK(WriteConsensusMetadata());

  // Replace tablet metadata superblock. This will set the tablet metadata state
  // to remote_tablet_data_state_.
  LOG_WITH_PREFIX(INFO) << "Remote bootstrap complete. Replacing tablet superblock.";
  UpdateStatusMessage("Replacing tablet superblock");
  new_superblock_.set_tablet_data_state(remote_tablet_data_state_);
  // The file lists only describe the transfer. RaftGroupMetadata never serializes them, so if they
  // were persisted, RemoteBootstrapSession::CreateSnapshot on this replica would see the on-disk
  // superblock differ from the in-memory one and fail every remote bootstrap sourced from it.
  new_superblock_.mutable_kv_store()->clear_rocksdb_files();
  new_superblock_.mutable_kv_store()->clear_snapshot_files();
  RETURN_NOT_OK(meta_->ReplaceSuperBlock(new_superblock_));

  if (FLAGS_remote_bootstrap_save_downloaded_metadata) {
    string meta_path = VERIFY_RESULT(fs_manager().GetRaftGroupMetadataPath(tablet_id_));
    string meta_copy_path = Format("$0.copy.$1.tmp", meta_path, start_time_micros_);
    RETURN_NOT_OK_PREPEND(CopyFile(Env::Default(), meta_path, meta_copy_path,
                                   WritableFileOptions()),
                          "Unable to make copy of tablet metadata");
  }

  succeeded_ = true;

  MAYBE_FAULT(FLAGS_TEST_fault_crash_bootstrap_client_before_changing_role);

  RETURN_NOT_OK_PREPEND(
      EndRemoteSession(), "Error closing remote bootstrap session " + session_id());

  return Status::OK();
}

Status RemoteBootstrapClient::VerifyChangeRoleSucceeded(
    const shared_ptr<consensus::Consensus>& shared_consensus) {

  if (!shared_consensus) {
    return STATUS(InvalidArgument, "Invalid consensus object");
  }

  auto start = MonoTime::Now();
  int backoff_ms = 1;
  const int kMaxBackoffMs = 256;
  RaftConfigPB committed_config;

  // The flag is read on each iteration, so a runtime change applies to a wait in progress.
  do {
    if (IsCancelled()) {
      return STATUS_FORMAT(
          ShutdownInProgress,
          "Abandoning VerifyChangeRoleSucceeded for peer $0: cancellation requested (likely "
          "tserver shutdown). The peer's data is already persisted; the leader will promote it "
          "to VOTER on the next RBS for this tablet.",
          permanent_uuid());
    }
    committed_config = shared_consensus->CommittedConfig();
    for (const auto& peer : committed_config.peers()) {
      if (peer.permanent_uuid() == permanent_uuid() &&
          (peer.member_type() == PeerMemberType::VOTER ||
           peer.member_type() == PeerMemberType::OBSERVER)) {
        return Status::OK();
      }
    }
    SleepFor(MonoDelta::FromMilliseconds(backoff_ms));
    backoff_ms = min(backoff_ms << 1, kMaxBackoffMs);
  } while (MonoTime::Now().GetDeltaSince(start).LessThan(
      MonoDelta::FromSeconds(FLAGS_committed_config_change_role_timeout_sec)));

  return STATUS(TimedOut,
                Format("Timed out waiting member type of peer $0 to change in the committed "
                       "config $1", permanent_uuid(),
                       committed_config.ShortDebugString()));
}

void RemoteBootstrapClient::UpdateStatusMessage(const string& message) {
  if (status_listener_ != nullptr) {
    status_listener_->StatusMessage("RemoteBootstrap: " + message);
  }
}

Status RemoteBootstrapClient::DownloadWALs() {
  CHECK(started_);

  // Delete and recreate WAL dir if it already exists, to ensure stray files are
  // not kept from previous bootstraps and runs.
  const string& wal_dir = meta_->wal_dir();
  if (env().FileExists(wal_dir)) {
    RETURN_NOT_OK(env().DeleteRecursively(wal_dir));
  }
  auto wal_table_top_dir = DirName(wal_dir);
  RETURN_NOT_OK_PREPEND(fs_manager().CreateDirIfMissing(wal_table_top_dir),
                        Format("Failed to create WAL table directory $0", wal_table_top_dir));

  // fsync() parent dir.
  RETURN_NOT_OK_PREPEND(env().SyncDir(DirName(wal_table_top_dir)),
                        Format("Failed to sync WAL root directory $0",
                               DirName(wal_table_top_dir)));

  RETURN_NOT_OK_PREPEND(env().CreateDir(wal_dir),
                        Format("Failed to create WAL tablet directory $0", wal_dir));

  // fsync() parent dir.
  RETURN_NOT_OK_PREPEND(env().SyncDir(wal_table_top_dir),
                        Format("Failed to sync WAL table directory $0", wal_table_top_dir));

  // Downloaded segments may start after the marker.
  if (quiescent_marker_) {
    LOG_WITH_PREFIX(INFO) << "Writing quiescent marker: " << quiescent_marker_->ShortDebugString();
    RETURN_NOT_OK(log::Log::WriteQuiescentMarkerFile(&env(), wal_dir, *quiescent_marker_));
  }

  // Download the WAL segments.
  uint64_t counter = 0;
  if (first_wal_seqno_) {
    LOG_WITH_PREFIX(INFO) << "Starting download of WAL segments starting from sequence number "
                          << first_wal_seqno_;
    for (;;) {
      uint64_t segment_seqno = first_wal_seqno_ + counter;
      UpdateStatusMessage(
          Format("Downloading WAL segment with seq. number $0 (#$1 in this session)",
                 segment_seqno, counter + 1));
      auto download_status = DownloadWAL(segment_seqno);
      if (!download_status.ok()) {
        std::string message_suffix;
        if (counter > 0) {
          message_suffix = Format(", downloaded segments in range: $0..$1",
                                      first_wal_seqno_, segment_seqno - 1);
        } else {
          message_suffix = ", no segments were downloaded";
        }
        if (download_status.IsNotFound()) {
          LOG_WITH_PREFIX(INFO) << "Stopped downloading WAL segments" << message_suffix;
          break;
        }
        LOG_WITH_PREFIX(WARNING) << "Downloading WAL segments failed: "
                                 << download_status << message_suffix;
        return download_status;
      }
      ++counter;
      if (PREDICT_FALSE(FLAGS_TEST_download_partial_wal_segments) && counter > 0) {
        LOG(INFO) << "Flag TEST_download_partial_wal_segments set to true. "
                  << "Stopping WAL files download after one file has been downloaded.";
        break;
      }
    }
  } else {
    auto num_segments = wal_seqnos_.size();
    LOG_WITH_PREFIX(INFO) << "Starting download of " << num_segments << " WAL segments...";
    for (uint64_t seg_seqno : wal_seqnos_) {
      UpdateStatusMessage(Format("Downloading WAL segment with seq. number $0 ($1/$2)",
                                 seg_seqno, counter + 1, num_segments));
      RETURN_NOT_OK(DownloadWAL(seg_seqno));
      ++counter;
    }
  }

  if (FLAGS_bytes_remote_bootstrap_durable_write_mb != 0) {
    // Persist directory so that recently downloaded files are accessible.
    RETURN_NOT_OK_PREPEND(env().SyncDir(wal_table_top_dir),
                          Format("Failed to sync WAL table directory $0", wal_table_top_dir));
  }

  RETURN_NOT_OK(CheckFreeDiskSpace());

  downloaded_wal_ = true;
  return Status::OK();
}

Status RemoteBootstrapClient::CreateTabletDirectories(const string& db_dir, FsManager* fs) {
  // Create the directory table-uuid first.
  RETURN_NOT_OK_PREPEND(fs->CreateDirIfMissing(DirName(db_dir)),
                        Format("Failed to create RocksDB table directory $0",
                               DirName(db_dir)));

  RETURN_NOT_OK_PREPEND(fs->CreateDirIfMissing(db_dir),
                        Format("Failed to create RocksDB tablet directory $0",
                               db_dir));

  for (const auto& component : components_) {
    RETURN_NOT_OK(component->CreateDirectories(db_dir, fs));
  }

  return Status::OK();
}

Status RemoteBootstrapClient::DownloadRocksDBFiles() {
  const auto& rocksdb_dir = meta_->rocksdb_dir();

  RETURN_NOT_OK(CreateTabletDirectories(rocksdb_dir, meta_->fs_manager()));

  DataIdPB data_id;
  data_id.set_type(DataIdPB::ROCKSDB_FILE);
  for (auto const& file_pb : new_superblock_.kv_store().rocksdb_files()) {
    RETURN_NOT_OK(CheckFreeDiskSpace());
    auto start = MonoTime::Now();
    RETURN_NOT_OK(downloader_.DownloadFile(
        file_pb, rocksdb_dir, &data_id,
        [&](size_t chunk_size) { status_listener_->IncrementSstDownloadProgress(chunk_size); },
        FLAGS_remote_bootstrap_skip_sst_compression));
    auto elapsed = MonoTime::Now().GetDeltaSince(start);
    UpdateStatusMessage(Format(
        "Downloaded file $0 of size $1 in $2 seconds (skip_compression: $3)", file_pb.name(),
        file_pb.size_bytes(), elapsed.ToSeconds(), FLAGS_remote_bootstrap_skip_sst_compression));
  }
  // To avoid adding new file type to remote bootstrap we move intents as subdir of regular DB.
  auto& env = this->env();
  RETURN_NOT_OK(MoveChildren(env, rocksdb_dir, docdb::IncludeIntents::kTrue));
  if (FLAGS_bytes_remote_bootstrap_durable_write_mb != 0) {
    // Persist directory so that recently downloaded files are accessible.
    RETURN_NOT_OK(env.SyncDir(rocksdb_dir));
  }
  RETURN_NOT_OK(CheckFreeDiskSpace());

  downloaded_rocksdb_files_ = true;
  return Status::OK();
}

Status RemoteBootstrapClient::DownloadWAL(uint64_t wal_segment_seqno) {
  VLOG_WITH_PREFIX(1) << "Downloading WAL segment with seqno " << wal_segment_seqno;
  RETURN_NOT_OK(CheckFreeDiskSpace());
  DataIdPB data_id;
  data_id.set_type(DataIdPB::LOG_SEGMENT);
  data_id.set_wal_segment_seqno(wal_segment_seqno);
  const auto dest_path = fs_manager().GetWalSegmentFilePath(meta_->wal_dir(), wal_segment_seqno);
  const auto temp_dest_path = dest_path + ".tmp";
  CancelableScopeExit delete_tmp_wal_se{[this, &temp_dest_path] {
    WARN_NOT_OK(env().DeleteFile(temp_dest_path), "Failed to delete temporary WAL segment");
  }};

  std::unique_ptr<WritableFile> writer;
  RETURN_NOT_OK_PREPEND(env().NewWritableFile(temp_dest_path, &writer),
                        "Unable to open file for writing");

  auto start = MonoTime::Now();
  RETURN_NOT_OK_PREPEND(downloader_.DownloadFile(data_id, writer.get()),
                        Format("Unable to download WAL segment with seq. number $0",
                               wal_segment_seqno));
  RETURN_NOT_OK(env().RenameFile(temp_dest_path, dest_path));
  auto elapsed = MonoTime::Now().GetDeltaSince(start);
  LOG_WITH_PREFIX(INFO) << "Downloaded WAL segment with seq. number " << wal_segment_seqno
                        << " of size " << writer->Size() << " in " << elapsed.ToSeconds()
                        << " seconds";
  delete_tmp_wal_se.Cancel();

  return Status::OK();
}

Status RemoteBootstrapClient::DownloadTabletBootstrapStateFile() {
  VLOG_WITH_PREFIX(1) << "Downloading retryable requests file";
  DataIdPB data_id;
  data_id.set_type(DataIdPB::RETRYABLE_REQUESTS);
  auto dest_path = tablet::TabletBootstrapStateManager::FilePath(meta_->wal_dir());
  const auto temp_dest_path = dest_path + ".tmp";
  CancelableScopeExit delete_tmp_file_se{[this, &temp_dest_path] {
    WARN_NOT_OK(
        env().DeleteFile(temp_dest_path), "Failed to delete temporary retryable requests file");
  }};

  std::unique_ptr<WritableFile> writer;
  RETURN_NOT_OK_PREPEND(env().NewWritableFile(temp_dest_path, &writer),
                        "Unable to open file for writing");

  auto start = MonoTime::Now();
  RETURN_NOT_OK_PREPEND(downloader_.DownloadFile(data_id, writer.get()),
                        "Unable to download retryable requests file");
  RETURN_NOT_OK(env().RenameFile(temp_dest_path, dest_path));
  auto elapsed = MonoTime::Now().GetDeltaSince(start);
  LOG_WITH_PREFIX(INFO) << "Downloaded retryable requests file of size " << writer->Size()
                        << " in " << elapsed.ToSeconds() << " seconds";
  delete_tmp_file_se.Cancel();

  return Status::OK();
}

Status RemoteBootstrapClient::WriteConsensusMetadata() {
  if (single_peer_config_) {
    // A private copy is not a member of the source's Raft group. Its committed config holds this
    // server alone, so its consensus elects it leader and never contacts the source's peers. The
    // term is carried over so that the log entries replayed from the source do not appear to come
    // from a future term.
    consensus::RaftConfigPB config;
    config.set_committed_op_index(consensus::kInvalidOpIdIndex);
    auto* peer = config.add_peers();
    *peer = *single_peer_config_;
    peer->set_member_type(consensus::PeerMemberType::VOTER);
    if (!cmeta_) {
      cmeta_ = VERIFY_RESULT(ConsensusMetadata::Create(
          &fs_manager(), tablet_id_, fs_manager().uuid(), config,
          remote_committed_cstate_->current_term()));
    } else {
      cmeta_->set_committed_config(config);
      cmeta_->set_current_term(remote_committed_cstate_->current_term());
    }
    return cmeta_->Flush();
  }

  // If we didn't find a previous consensus meta file, create one.
  if (!cmeta_) {
    cmeta_ = VERIFY_RESULT(ConsensusMetadata::Create(
        &fs_manager(), tablet_id_, fs_manager().uuid(), remote_committed_cstate_->config(),
        remote_committed_cstate_->current_term()));
  } else {
    // Otherwise, update the consensus metadata to reflect the config and term
    // sent by the remote bootstrap source.
    cmeta_->MergeCommittedConsensusStatePB(*remote_committed_cstate_);
  }

  if (pending_config_op_id_from_rbs_.is_valid_not_empty()) {
    cmeta_->set_pending_config_op_id_from_rbs(pending_config_op_id_from_rbs_);
  }
  RETURN_NOT_OK(cmeta_->Flush());

  if (FLAGS_remote_bootstrap_save_downloaded_metadata) {
    string cmeta_path = VERIFY_RESULT(fs_manager().GetConsensusMetadataPath(tablet_id_));
    string cmeta_copy_path = Format("$0.copy.$1.tmp", cmeta_path, start_time_micros_);
    RETURN_NOT_OK_PREPEND(CopyFile(Env::Default(), cmeta_path, cmeta_copy_path,
                                   WritableFileOptions()),
                          "Unable to make copy of consensus metadata");
  }

  return Status::OK();
}

uint64_t RemoteBootstrapClient::GetTotalDataSizeBytes(
    const tablet::RaftGroupReplicaSuperBlockPB& superblock) const {
  uint64_t total_data_size_bytes = 0;
  for (const auto& file : superblock.kv_store().rocksdb_files()) {
    total_data_size_bytes += file.size_bytes();
  }
  return total_data_size_bytes;
}

Status RemoteBootstrapClient::CheckDiskSpace(
    const tablet::RaftGroupReplicaSuperBlockPB& superblock, const string& rocksdb_dir,
    const string& wal_root_dir) {
  // Apply the same thresholds that reject writes when the disk is close to full.
  // TODO: May check the free space with the data size to be downloaded accounted for, so that
  // the download can be avoided if the disk would be close to full after downloading.
  data_disk_checker_.emplace(fs_manager().env(), rocksdb_dir, /* always_check_disk = */ true);
  wal_disk_checker_.emplace(fs_manager().env(), wal_root_dir, /* always_check_disk = */ true);
  RETURN_NOT_OK(CheckFreeDiskSpace());

  const auto max_size_ratio = FLAGS_rbs_data_size_to_disk_space_ratio_threshold;
  if (PREDICT_FALSE(max_size_ratio <= 0)) {
    return Status::OK();
  }

  auto total_data_size_bytes = GetTotalDataSizeBytes(superblock);
  const uint64 free_space_bytes =
      VERIFY_RESULT(fs_manager().GetFreeSpaceBytes(rocksdb_dir));
  if (total_data_size_bytes > free_space_bytes * max_size_ratio) {
    return STATUS_FORMAT(IOError, "Not enough disk space for bootstrap. path: $0, "
                         "free spaces: $1 bytes, need $2 bytes",
                         rocksdb_dir, free_space_bytes, total_data_size_bytes);
  }
  return Status::OK();
}

Status RemoteBootstrapClient::CheckFreeDiskSpace() {
  for (auto* checker : {&data_disk_checker_, &wal_disk_checker_}) {
    if (*checker && !(*checker)->HasSufficientDiskSpace()) {
      return STATUS_FORMAT(
          IOError, "Not enough disk space for bootstrap. Path $0 has insufficient disk space",
          (*checker)->path());
    }
  }
  return Status::OK();
}

} // namespace tserver
} // namespace yb
