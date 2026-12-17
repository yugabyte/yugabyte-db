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

#include "yb/master/sys_catalog.h"

#include <algorithm>
#include <cmath>
#include <memory>

#include <rapidjson/document.h>

#include "yb/client/client.h"

#include "yb/common/colocated_util.h"
#include "yb/common/pg_catversions.h"
#include "yb/common/ql_protocol_util.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/tablespace_parser.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_peers.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_anchor_registry.h"
#include "yb/consensus/multi_raft_batcher.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/quorum_util.h"
#include "yb/consensus/retryable_requests.h"
#include "yb/consensus/state_change_context.h"

#include "yb/docdb/doc_rowwise_iterator.h"
#include "yb/docdb/docdb_pgapi.h"

#include "yb/dockv/partial_row.h"
#include "yb/dockv/partition.h"
#include "yb/dockv/reader_projection.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/bind.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master.h"
#include "yb/master/master_auto_flags_manager.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_snapshot_coordinator.h"
#include "yb/master/master_util.h"
#include "yb/master/sys_catalog_writer.h"
#include "yb/master/xcluster/xcluster_manager.h"
#include "yb/master/ysql/ysql_manager_if.h"

#include "yb/qlexpr/index.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/thread_pool.h"

#include "yb/tablet/operations/change_metadata_operation.h"
#include "yb/tablet/persistence_gate.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/write_query.h"

#include "yb/tserver/tablet_memory_manager.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver.messages.h"

#include "yb/util/debug/trace_event.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/net/dns_resolver.h"
#include "yb/util/random_util.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/threadpool.h"

using namespace std::literals; // NOLINT
using namespace yb::size_literals;

using std::shared_ptr;
using std::unique_ptr;
using std::string;
using std::vector;

using yb::consensus::CONSENSUS_CONFIG_ACTIVE;
using yb::consensus::ConsensusMetadata;
using yb::consensus::RaftConfigPB;
using yb::consensus::RaftPeerPB;
using yb::log::Log;
using yb::tserver::WriteResponsePB;
using yb::consensus::StateChangeContext;
using yb::consensus::StateChangeReason;

DEFINE_UNKNOWN_bool(notify_peer_of_removal_from_cluster, true,
            "Notify a peer after it has been removed from the cluster.");
TAG_FLAG(notify_peer_of_removal_from_cluster, hidden);
TAG_FLAG(notify_peer_of_removal_from_cluster, advanced);

METRIC_DEFINE_event_stats(
  server, dns_resolve_latency_during_sys_catalog_setup,
  "yb.master.SysCatalogTable.SetupConfig DNS Resolve",
  yb::MetricUnit::kMicroseconds,
  "Microseconds spent resolving DNS requests during SysCatalogTable::SetupConfig");
METRIC_DEFINE_counter(
  server, sys_catalog_peer_write_count,
  "yb.master.SysCatalogTable Count of Writes",
  yb::MetricUnit::kRequests,
  "Number of writes to disk handled by the system catalog.");

THREAD_POOL_METRICS_DEFINE(server, sys_catalog_full_compaction_pool,
    "Thread pool for scheduled and statistics-based full compactions of the sys catalog tablet.");

DECLARE_bool(create_initial_sys_catalog_snapshot);
DECLARE_int32(master_discovery_timeout_ms);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_int32(snapshot_cleanup_pool_size);
DECLARE_bool(TEST_check_catalog_version_overflow);

DEFINE_UNKNOWN_int32(sys_catalog_write_timeout_ms, 60000, "Timeout for writes into system catalog");
DEFINE_UNKNOWN_uint64(copy_tables_batch_bytes, 500_KB,
    "Max bytes per batch for copy pg sql tables");
DEFINE_RUNTIME_uint64(delete_systable_rows_batch_bytes, 500_KB,
    "Max bytes per batch for delete pg sql table rows");

DEFINE_test_flag(int32, sys_catalog_write_rejection_percentage, 0,
  "Reject specified percentage of sys catalog writes.");

DEFINE_test_flag(double, simulate_catalog_message_read_failure, 0.0,
                 "Inject random failure of pg_yb_invalidation_messages read from sys_catalog.");

namespace yb::master {

namespace {

constexpr int32_t kDefaultMasterBlockCacheSizePercentage = 25;
const std::string kLogPrefix = "system tablet: ";

}

void MaxOidPerSpace::UpdateWithOid(uint32_t oid) {
  if (oid < kPgUpperBoundNormalObjectId) {
    for_normal_space_ = std::max(for_normal_space_, oid);
  } else if (oid >= kPgFirstSecondarySpaceObjectId && oid < kPgUpperBoundSecondarySpaceObjectId) {
    for_secondary_space_ = std::max(for_secondary_space_, oid);
  }
}

std::string MaxOidPerSpace::ToString() const {
  return YB_CLASS_TO_STRING(for_normal_space, for_secondary_space);
}

std::string SysCatalogTable::schema_column_type() { return kSysCatalogTableColType; }

std::string SysCatalogTable::schema_column_id() { return kSysCatalogTableColId; }

std::string SysCatalogTable::schema_column_metadata() { return kSysCatalogTableColMetadata; }

SysCatalogTable::SysCatalogTable(Master* master, MetricRegistry* metrics)
    : doc_read_context_(std::make_unique<docdb::DocReadContext>(
          kLogPrefix, TableType::YQL_TABLE_TYPE,
          docdb::Index::kFalse, std::make_shared<dockv::SchemaPackingRegistry>(kLogPrefix),
          BuildTableSchema(), kSysCatalogSchemaVersion)),
      metric_registry_(metrics),
      metric_entity_(METRIC_ENTITY_server.Instantiate(metric_registry_, "yb.master")),
      master_(master) {}

SysCatalogTable::~SysCatalogTable() {}

Status SysCatalogTable::Start(ElectedLeaderCallback leader_cb) {
  leader_cb_ = std::move(leader_cb);
  RETURN_NOT_OK(ThreadPoolBuilder("inform_removed_master").Build(&inform_removed_master_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("raft").Build(&raft_pool_));
  raft_notifications_pool_ = std::make_unique<rpc::ThreadPool>(rpc::ThreadPoolOptions {
    .name = "raft_notifications",
    .max_workers = rpc::ThreadPoolOptions::kUnlimitedWorkers
  });
  SCHECK_GT(FLAGS_snapshot_cleanup_pool_size, 0, InvalidArgument,
            "snapshot_cleanup_pool_size must be positive");
  RETURN_NOT_OK(ThreadPoolBuilder("snapshot-cleanup")
                    .set_min_threads(1)
                    .set_max_threads(FLAGS_snapshot_cleanup_pool_size)
                    .Build(&snapshot_cleanup_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("prepare").set_min_threads(1).Build(&tablet_prepare_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("append").set_min_threads(1).Build(&append_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("log-sync").set_min_threads(1).Build(&log_sync_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("log-alloc").set_min_threads(1).Build(&allocation_pool_));
  RETURN_NOT_OK(ThreadPoolBuilder("full-compaction")
                    .set_max_threads(1)
                    .set_metrics(THREAD_POOL_METRICS_INSTANCE(
                        metric_entity_, sys_catalog_full_compaction_pool))
                    .Build(&full_compaction_pool_));

  setup_config_dns_stats_ = METRIC_dns_resolve_latency_during_sys_catalog_setup.Instantiate(
      metric_entity_);
  peer_write_count = METRIC_sys_catalog_peer_write_count.Instantiate(metric_entity_);
  return Status::OK();
}

void SysCatalogTable::StartShutdown() {
  // A removed master going into shell mode (GoIntoShellMode) can race with process shutdown
  // (CatalogManager::StartShutdown / CompleteShutdown). Both drive the tablet peer's two-phase
  // shutdown, so the controller makes each phase run at most once and in order.
  auto scope = shutdown_controller_.CheckedStartShutdown();
  if (!scope) {
    return;
  }

  if (mem_manager_) {
    mem_manager_->Shutdown();
  }
  if (full_compaction_manager_) {
    full_compaction_manager_->Shutdown();
  }
  auto peer = tablet_peer();
  if (peer) {
    CHECK(peer->StartShutdown(
        tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kFalse));
  }

  if (multi_raft_manager_) {
    multi_raft_manager_->StartShutdown();
  }
}

void SysCatalogTable::CompleteShutdown() {
  auto scope = shutdown_controller_.CheckedCompleteShutdown();
  if (!scope) {
    return;
  }

  auto peer = tablet_peer();
  if (peer) {
    peer->CompleteShutdown();
  }
  inform_removed_master_pool_->Shutdown();
  snapshot_cleanup_pool_->Shutdown();
  full_compaction_pool_->Shutdown();
  raft_pool_->Shutdown();
  tablet_prepare_pool_->Shutdown();
  if (multi_raft_manager_) {
    multi_raft_manager_->CompleteShutdown();
  }
}

Status SysCatalogTable::ConvertConfigToMasterAddresses(
    const RaftConfigPB& config,
    bool check_missing_uuids) {
  auto loaded_master_addresses = std::make_shared<server::MasterAddresses>();
  bool has_missing_uuids = false;
  for (const auto& peer : config.peers()) {
    if (check_missing_uuids && !peer.has_permanent_uuid()) {
      LOG(WARNING) << "No uuid for master peer: " << peer.ShortDebugString();
      has_missing_uuids = true;
      break;
    }

    loaded_master_addresses->emplace_back();
    auto& list = loaded_master_addresses->back();
    for (const auto& hp : peer.last_known_private_addr()) {
      list.push_back(HostPortFromPB(hp));
    }
    for (const auto& hp : peer.last_known_broadcast_addr()) {
      list.push_back(HostPortFromPB(hp));
    }
  }

  if (has_missing_uuids) {
    return STATUS(IllegalState, "Trying to load distributed config, but had missing uuids.");
  }

  master_->SetMasterAddresses(loaded_master_addresses);

  return Status::OK();
}

Status SysCatalogTable::CreateAndFlushConsensusMeta(
    FsManager* fs_manager,
    const RaftConfigPB& config,
    int64_t current_term) {
  string tablet_id = kSysCatalogTabletId;
  std::unique_ptr<ConsensusMetadata> cmeta = VERIFY_RESULT_PREPEND(
      ConsensusMetadata::Create(fs_manager, tablet_id, fs_manager->uuid(), config, current_term),
      "Unable to persist consensus metadata for tablet " + tablet_id);
  return Status::OK();
}

Status SysCatalogTable::Load(FsManager* fs_manager) {
  LOG(INFO) << "Trying to load previous SysCatalogTable data from disk";
  // Load Metadata Information from disk
  auto metadata = VERIFY_RESULT(tablet::RaftGroupMetadata::Load(fs_manager, kSysCatalogTabletId));

  // Verify that the schema is the current one
  if (!metadata->schema()->Equals(doc_read_context_->schema())) {
    // TODO: In this case we probably should execute the migration step.
    return(STATUS(Corruption, "Unexpected schema", metadata->schema()->ToString()));
  }

  // Update partition schema of old SysCatalogTable. SysCatalogTable should be non-partitioned.
  if (metadata->partition_schema()->IsHashPartitioning()) {
    LOG(INFO) << "Updating partition schema of SysCatalogTable ...";
    dockv::PartitionSchema partition_schema;
    RETURN_NOT_OK(dockv::PartitionSchema::FromPB(
        PartitionSchemaPB(), *metadata->schema(), &partition_schema));
    metadata->SetPartitionSchema(partition_schema);
    RETURN_NOT_OK(metadata->Flush());
  }

  // TODO(bogdan) we should revisit this as well as next step to understand what happens if you
  // started on this local config, but the consensus layer has a different config? (essentially,
  // if your local cmeta is stale...
  //
  // Allow for statically and explicitly assigning the consensus configuration and roles through
  // the master configuration on startup.
  //
  // TODO: The following assumptions need revisiting:
  // 1. We always believe the local config options for who is in the consensus configuration.
  // 2. We always want to look up all node's UUIDs on start (via RPC).
  //    - TODO: Cache UUIDs. See KUDU-526.
  string tablet_id = metadata->raft_group_id();
  std::unique_ptr<ConsensusMetadata> cmeta;
  RETURN_NOT_OK_PREPEND(ConsensusMetadata::Load(fs_manager, tablet_id, fs_manager->uuid(), &cmeta),
                        "Unable to load consensus metadata for tablet " + tablet_id);

  const RaftConfigPB& loaded_config = cmeta->active_config();
  DCHECK(!loaded_config.peers().empty()) << "Loaded consensus metadata, but had no peers!";

  if (loaded_config.peers().empty()) {
    return STATUS(IllegalState, "Trying to load distributed config, but contains no peers.");
  }

  if (loaded_config.peers().size() > 1) {
    LOG(INFO) << "Configuring consensus for distributed operation...";
    RETURN_NOT_OK(ConvertConfigToMasterAddresses(loaded_config, true));
  } else {
    LOG(INFO) << "Configuring consensus for local operation...";
    // We know we have exactly one peer.
    const auto& peer = loaded_config.peers().Get(0);
    if (!peer.has_permanent_uuid()) {
      return STATUS(IllegalState, "Loaded consesnsus metadata, but peer did not have a uuid");
    }
    if (peer.permanent_uuid() != fs_manager->uuid()) {
      return STATUS(IllegalState, Format(
          "Loaded consensus metadata, but peer uuid ($0) was different than our uuid ($1)",
          peer.permanent_uuid(), fs_manager->uuid()));
    }
  }

  return SetupTablet(metadata);
}

Status SysCatalogTable::CreateNew(FsManager *fs_manager) {
  LOG(INFO) << "Creating new SysCatalogTable data";
  // Create the new Metadata
  Schema schema = BuildTableSchema();
  dockv::PartitionSchema partition_schema;
  RETURN_NOT_OK(dockv::PartitionSchema::FromPB(PartitionSchemaPB(), schema, &partition_schema));

  vector<dockv::YBPartialRow> split_rows;
  vector<dockv::Partition> partitions;
  RETURN_NOT_OK(partition_schema.CreatePartitions(split_rows, schema, &partitions));
  DCHECK_EQ(1, partitions.size());

  auto table_info = std::make_shared<tablet::TableInfo>(
      consensus::MakeTabletLogPrefix(kSysCatalogTabletId, fs_manager->uuid()),
      tablet::Primary::kTrue, kSysCatalogTableId, "" /* namespace_name */, kSystemNamespaceId,
      table_name(),
      TableType::YQL_TABLE_TYPE,
      schema, qlexpr::IndexMap(), std::nullopt /* index_info */, 0 /* schema_version */,
      partition_schema, OpId{}, HybridTime{}, "" /* pg_table_id */,
      tablet::SkipTableTombstoneCheck::kTrue);
  string data_root_dir = fs_manager->GetDataRootDirs()[0];
  fs_manager->SetTabletPathByDataPath(kSysCatalogTabletId, data_root_dir);
  auto metadata = VERIFY_RESULT(tablet::RaftGroupMetadata::CreateNew(tablet::RaftGroupMetadataData {
    .fs_manager = fs_manager,
    .table_info = table_info,
    .raft_group_id = kSysCatalogTabletId,
    .partition = partitions[0],
    .tablet_data_state = tablet::TABLET_DATA_READY,
    .snapshot_schedules = {},
    .hosted_services = {},
  }, data_root_dir));

  RaftConfigPB config;
  RETURN_NOT_OK_PREPEND(SetupConfig(master_->opts(), &config),
                        "Failed to initialize distributed config");

  RETURN_NOT_OK(CreateAndFlushConsensusMeta(fs_manager, config, consensus::kMinimumTerm));

  return SetupTablet(metadata);
}

Status SysCatalogTable::SetupConfig(const MasterOptions& options,
                                    RaftConfigPB* committed_config) {
  // Build the set of followers from our server options.
  auto master_addresses = options.GetMasterAddresses();  // ENG-285

  // Now resolve UUIDs.
  // By the time a SysCatalogTable is created and initted, the masters should be
  // starting up, so this should be fine to do.
  DCHECK(master_->messenger());
  RaftConfigPB resolved_config;
  resolved_config.set_committed_op_index(consensus::kInvalidOpIdIndex);

  ScopedDnsTracker dns_tracker(setup_config_dns_stats_);
  for (const auto& list : *options.GetMasterAddresses()) {
    LOG(INFO) << "Determining permanent_uuid for " + yb::ToString(list);
    RaftPeerPB new_peer;
    // TODO: Use ConsensusMetadata to cache the results of these lookups so
    // we only require RPC access to the full consensus configuration on first startup.
    // See KUDU-526.
    RETURN_NOT_OK_PREPEND(
      consensus::SetPermanentUuidForRemotePeer(
        &master_->proxy_cache(),
        std::chrono::milliseconds(FLAGS_master_discovery_timeout_ms),
        list,
        &new_peer),
      Format("Unable to resolve UUID for $0", yb::ToString(list)));
    resolved_config.add_peers()->Swap(&new_peer);
  }

  LOG(INFO) << "Setting up raft configuration: " << resolved_config.ShortDebugString();

  RETURN_NOT_OK(consensus::VerifyRaftConfig(resolved_config, consensus::COMMITTED_QUORUM));

  *committed_config = resolved_config;
  return Status::OK();
}

void SysCatalogTable::SysCatalogStateChanged(
    const string& tablet_id,
    std::shared_ptr<StateChangeContext> context) {
  CHECK_EQ(tablet_id, tablet_peer()->tablet_id());
  auto consensus_result = tablet_peer()->GetConsensus();
  if (!consensus_result) {
    LOG_WITH_PREFIX(WARNING) << "Received notification of tablet state change "
                             << "but tablet no longer running. Tablet ID: "
                             << tablet_id << ". Reason: " << context->ToString();
    return;
  }
  auto& consensus = consensus_result.get();

  // We use the active config, in case there is a pending one with this peer becoming the voter,
  // that allows its role to be determined correctly as the LEADER and so loads the sys catalog.
  // Done as part of ENG-286.
  consensus::ConsensusStatePB cstate = context->is_config_locked() ?
      consensus->ConsensusStateUnlocked(CONSENSUS_CONFIG_ACTIVE) :
      consensus->ConsensusState(CONSENSUS_CONFIG_ACTIVE);
  LOG_WITH_PREFIX(INFO) << "SysCatalogTable state changed. Locked=" << context->is_config_locked_
                        << ". Reason: " << context->ToString()
                        << ". Latest consensus state: " << cstate.ShortDebugString();
  PeerRole role = GetConsensusRole(tablet_peer()->permanent_uuid(), cstate);
  LOG_WITH_PREFIX(INFO) << "This master's current role is: "
                        << PeerRole_Name(role);

  // For LEADER election case only, load the sysCatalog into memory via the callback.
  // Note that for a *single* master case, the TABLET_PEER_START is being overloaded to imply a
  // leader creation step, as there is no election done per-se.
  // For the change config case, LEADER is the one which started the operation, so new role is same
  // as its old role of LEADER and hence it need not reload the sysCatalog via the callback.
  if (role == PeerRole::LEADER &&
      (context->reason == StateChangeReason::NEW_LEADER_ELECTED ||
       (cstate.config().peers_size() == 1 &&
        context->reason == StateChangeReason::TABLET_PEER_STARTED))) {
    // A single master can win its first election before TABLET_PEER_STARTED is reported, so both
    // notifications see it as leader of the same term. Load the sys catalog only once per term.
    if (leader_cb_term_.exchange(cstate.current_term()) != cstate.current_term()) {
      CHECK_OK(leader_cb_.Run());
    }
  }

  if (context->reason == StateChangeReason::NEW_LEADER_ELECTED) {
    auto client_future = master_->client_future();

    // Check if client was already initialized, otherwise we don't have to refresh master leader,
    // since it will be fetched as part of initialization.
    if (client_future.wait_for(0ms) == std::future_status::ready) {
      client_future.get()->RefreshMasterLeaderAddressAsync();
    }
  }

  // Perform any further changes for context based reasons.
  // For config change peer update, both leader and follower need to update their in-memory state.
  // NOTE: if there are any errors, we check in debug mode, but ignore the error in non-debug case.
  if (context->reason == StateChangeReason::LEADER_CONFIG_CHANGE_COMPLETE ||
      context->reason == StateChangeReason::FOLLOWER_CONFIG_CHANGE_COMPLETE) {
    int new_count = context->change_record.new_config().peers_size();
    int old_count = context->change_record.old_config().peers_size();

    LOG(INFO) << "Processing context '" << context->ToString()
              << "' - new count " << new_count << ", old count " << old_count;
    // For Sys Catalog config changes which don't have 'unsafe_config_change' set - if new_config
    // and old_config have the same number of peers, then the change config must have been a
    // ROLE_CHANGE, thus old_config must have exactly one more peer in transition (PRE_VOTER or
    // PRE_OBSERVER) when compared against new_config.
    //
    // The above might not hold true for config changes where 'unsafe_config_change' is set. Hence
    // we use severity level WARNING as opposed to FATAL below to avoid running into a crash loop.
    if (new_count == old_count) {
      auto old_config_peers_transition_count =
          CountServersInTransition(context->change_record.old_config());
      auto new_config_peers_transition_count =
          CountServersInTransition(context->change_record.new_config());
      if (old_config_peers_transition_count - new_config_peers_transition_count != 1) {
        LOG(WARNING) << "Expected old config to have exactly one additional server in transition "
                     << "(PRE_VOTER or PRE_OBSERVER) when compared against new config, but found "
                     << old_config_peers_transition_count << " transitioning servers in old config "
                     << context->change_record.old_config().ShortDebugString() << " and "
                     << new_config_peers_transition_count << "transitioning servers in new config "
                     << context->change_record.new_config().ShortDebugString();
      }
    } else if (std::abs(new_count - old_count) != 1) {
      LOG(WARNING) << "Expected exactly one server addition or deletion, found " << new_count
                   << " servers in new config and " << old_count << " servers in old config.";
    }

    Status s = master_->ResetMemoryState(context->change_record.new_config());
    if (!s.ok()) {
      LOG(WARNING) << "Change Memory state failed " << s.ToString();
      DCHECK(false);
      return;
    }

    // Try to make the removed master, go back to shell mode so as not to ping this cluster.
    // This is best effort and should not perform any fatals or checks.
    if (FLAGS_notify_peer_of_removal_from_cluster &&
        context->reason == StateChangeReason::LEADER_CONFIG_CHANGE_COMPLETE &&
        context->remove_uuid != "") {
      RaftPeerPB peer;
      LOG(INFO) << "Asking " << context->remove_uuid << " to go into shell mode";
      WARN_NOT_OK(GetRaftConfigMember(context->change_record.old_config(),
                                      context->remove_uuid,
                                      &peer),
                  Format("Could not find uuid=$0 in config.", context->remove_uuid));
      WARN_NOT_OK(
          inform_removed_master_pool_->SubmitFunc(
              [this, host_port = DesiredHostPort(peer, master_->MakeCloudInfoPB())]() {
            WARN_NOT_OK(master_->InformRemovedMaster(host_port),
                        "Failed to inform removed master " + host_port.ShortDebugString());
          }),
          Format("Error submitting removal task for uuid=$0", context->remove_uuid));
    }
  } else {
    VLOG(2) << "Reason '" << context->ToString() << "' provided in state change context, "
            << "no action needed.";
  }
}

Status SysCatalogTable::GoIntoShellMode() {
  CHECK(tablet_peer());
  StartShutdown();
  CompleteShutdown();

  // Remove on-disk log, cmeta and tablet superblocks.
  RETURN_NOT_OK(tserver::DeleteTabletData(tablet_peer()->tablet_metadata(),
                                          tablet::TABLET_DATA_DELETED,
                                          master_->fs_manager()->uuid(),
                                          yb::OpId()));
  RETURN_NOT_OK(master_->fs_manager()->DeleteFileSystemLayout());
  std::shared_ptr<tablet::TabletPeer> null_tablet_peer(nullptr);
  std::atomic_store(&tablet_peer_, null_tablet_peer);
  inform_removed_master_pool_.reset();
  raft_pool_.reset();
  snapshot_cleanup_pool_.reset();
  tablet_prepare_pool_.reset();

  return Status::OK();
}

void SysCatalogTable::SetupTabletPeer(const scoped_refptr<tablet::RaftGroupMetadata>& metadata) {
  InitLocalRaftPeerPB();

  multi_raft_manager_ = std::make_unique<consensus::MultiRaftManager>(master_->messenger(),
                                                                      &master_->proxy_cache(),
                                                                      local_peer_pb_.cloud_info());

  if (!persistence_gate_) {
    // With the op's term: a catalog write admitted while this master was ready in an earlier term
    // can be appended in a later one before that term's catalog load has refreshed the map.  Such
    // a write gets LeaderNotReadyToServe, which the client retries.
    persistence_gate_ = std::make_unique<tablet::PersistenceGate>(
        [xcluster_manager = master_->catalog_manager_impl()->GetXClusterManagerImpl()](
            int64_t op_term, uint32_t database_oid) {
          return xcluster_manager->GetPersistenceBlockedThrough(op_term, database_oid);
        },
        metric_entity_);
  }

  // TODO: handle crash mid-creation of tablet? do we ever end up with a
  // partially created tablet here?
  auto tablet_peer = std::make_shared<tablet::TabletPeer>(
      metadata, local_peer_pb_, scoped_refptr<server::Clock>(master_->clock()),
      metadata->fs_manager()->uuid(),
      Bind(&SysCatalogTable::SysCatalogStateChanged, Unretained(this), metadata->raft_group_id()),
      metric_registry_, /*tablet_splitter=*/nullptr, persistence_gate_.get(),
      /*ysql_lease_check=*/nullptr, master_->client_future());

  leader_cb_term_ = -1;
  std::atomic_store(&tablet_peer_, tablet_peer);
}

Status SysCatalogTable::SetupTablet(const scoped_refptr<tablet::RaftGroupMetadata>& metadata) {
  SetupTabletPeer(metadata);
  return OpenTablet(metadata);
}

Status SysCatalogTable::OpenTablet(const scoped_refptr<tablet::RaftGroupMetadata>& metadata) {
  CHECK(tablet_peer());

  tablet::TabletPtr tablet;
  scoped_refptr<Log> log;
  consensus::ConsensusBootstrapInfo consensus_info;

  auto bootstrap_state_manager = std::make_shared<tablet::TabletBootstrapStateManager>(
      metadata->raft_group_id(), metadata->fs_manager(), metadata->wal_dir());
  RETURN_NOT_OK(bootstrap_state_manager->Init());

  consensus::RetryableRequests retryable_requests(master_->mem_tracker(), LogPrefix());
  retryable_requests.SetServerClock(master_->clock());
  retryable_requests.SetRequestTimeout(FLAGS_retryable_request_timeout_secs);

  RETURN_NOT_OK(tablet_peer()->SetBootstrapping());
  tablet::TabletOptions tablet_options;

  // Returns a vector that includes the tablet peer associated with master, or an empty vector if
  // there is no tablet peer.
  const auto get_peers_lambda = [this]() -> std::vector<tablet::TabletPeerPtr> {
    auto peer = tablet_peer();
    if (!peer) {
      return {};
    }
    return { std::move(peer) };
  };

  full_compaction_manager_ = std::make_unique<tserver::FullCompactionManager>(
      get_peers_lambda, server::ClockPtr(master_->clock()));

  mem_manager_ = std::make_shared<tserver::TabletMemoryManager>(
      &tablet_options,
      master_->mem_tracker(),
      kDefaultMasterBlockCacheSizePercentage,
      GetMetricEntity(),
      get_peers_lambda);

  tablet::TabletInitData tablet_init_data = {
      .metadata = metadata,
      .client_future = master_->client_future(),
      .clock = scoped_refptr<server::Clock>(master_->clock()),
      .parent_mem_tracker = mem_manager_->tablets_overhead_mem_tracker(),
      .parent_block_based_table_mem_tracker = mem_manager_->block_based_table_mem_tracker(),
      .parent_block_based_table_builder_mem_tracker =
          mem_manager_->block_based_table_builder_mem_tracker(),
      .read_wal_mem_tracker = mem_manager_->read_wal_mem_tracker(),
      .metric_registry = metric_registry_,
      .log_anchor_registry = tablet_peer()->log_anchor_registry(),
      .tablet_options = tablet_options,
      .mutable_tablet_options = tablet::MutableTabletOptions{},
      .log_prefix_suffix = " P " + tablet_peer()->permanent_uuid(),
      .tablet_context = tablet_peer().get(),
      .transaction_participant_context = tablet_peer().get(),
      .local_tablet_filter = client::LocalTabletFilter(),
      // This is only required if the sys catalog tablet is also acting as a transaction status
      // tablet, which it does not as of 12/06/2019. This could have been a nullptr, but putting
      // the TabletPeer here in case we need this for rolling master upgrades when we do enable
      // storing transaction status records in the sys catalog tablet.
      .transaction_coordinator_context = tablet_peer().get(),
      // Disable transactions if we are creating the initial sys catalog snapshot.
      // initdb is much faster with transactions disabled.
      .txns_enabled = tablet::TransactionsEnabled(!FLAGS_create_initial_sys_catalog_snapshot),
      .is_sys_catalog = tablet::IsSysCatalogTablet::kTrue,
      .snapshot_coordinator = &master_->snapshot_coordinator(),
      .tablet_splitter = nullptr,
      .allowed_history_cutoff_provider = std::bind(
          &CatalogManager::AllowedHistoryCutoffProvider, master_->catalog_manager_impl(),
          std::placeholders::_1),
      .transaction_manager_provider = nullptr,
      .auto_flags_manager = master_->GetAutoFlagsManagerImpl(),
      .full_compaction_pool = full_compaction_pool_.get(),
      .admin_triggered_compaction_pool = nullptr,
      .intent_cleanup_pool = raft_pool(),
      // We don't support splitting the catalog tablet, this field is unneeded.
      .post_split_compaction_added = nullptr,
      .tier_migration_hooks = nullptr,
      // Metadata cache is not used on master.
      .metadata_cache = nullptr,
  };
  tablet::BootstrapTabletData data = {
      .tablet_init_data = tablet_init_data,
      .listener = tablet_peer()->status_listener(),
      .append_pool = append_pool(),
      .allocation_pool = allocation_pool_.get(),
      .log_sync_pool = log_sync_pool(),
      .retryable_requests = &retryable_requests,
      .bootstrap_state_manager = bootstrap_state_manager.get(),
      .bootstrap_retryable_requests = true
  };
  RETURN_NOT_OK(BootstrapTablet(data, &tablet, &log, &consensus_info));

  // TODO: Do we have a setSplittable(false) or something from the outside is
  // handling split in the TS?

  RETURN_NOT_OK_PREPEND(
      tablet_peer()->InitTabletPeer(
          tablet,
          master_->mem_tracker(),
          master_->messenger(),
          master_->messenger()->ThreadPoolPtr(),
          &master_->proxy_cache(),
          log,
          tablet->GetTableMetricsEntity(),
          tablet->GetTabletMetricsEntity(),
          raft_pool(),
          snapshot_cleanup_pool(),
          raft_notifications_pool(),
          tablet_prepare_pool(),
          &retryable_requests,
          bootstrap_state_manager,
          nullptr,
          multi_raft_manager_.get(),
          nullptr /* flush_bootstrap_state_pool */),
      "Failed to Init() TabletPeer");

  RETURN_NOT_OK_PREPEND(tablet_peer()->Start(consensus_info), "Failed to Start() TabletPeer");

  tablet_peer()->RegisterMaintenanceOps(master_->maintenance_manager());

  // A YSQL PITR leaves catalog files behind a hybrid time filter, and a restart before their
  // compaction ran would keep them.
  tablet->TriggerHybridTimeFilterCompactionIfNeeded();

  if (!tablet->schema()->Equals(doc_read_context_->schema())) {
    return STATUS(Corruption, "Unexpected schema", tablet->schema()->ToString());
  }
  RETURN_NOT_OK(mem_manager_->Init());
  return full_compaction_manager_->Init();
}

std::string SysCatalogTable::LogPrefix() const {
  return Format("T $0 P $1 [$2]: ",
                tablet_peer()->tablet_id(),
                tablet_peer()->permanent_uuid(),
                table_name());
}

Status SysCatalogTable::WaitUntilRunning() {
  TRACE_EVENT0("master", "SysCatalogTable::WaitUntilRunning");
  int seconds_waited = 0;
  while (true) {
    Status status = tablet_peer()->WaitUntilConsensusRunning(MonoDelta::FromSeconds(1));
    seconds_waited++;
    if (status.ok()) {
      LOG_WITH_PREFIX(INFO) << "configured and running, proceeding with master startup.";
      break;
    }
    if (status.IsTimedOut()) {
      LOG_WITH_PREFIX(INFO) <<  "not online yet (have been trying for "
                               << seconds_waited << " seconds)";
      continue;
    }
    // if the status is not OK or TimedOut return it.
    return status;
  }
  return Status::OK();
}

Status SysCatalogTable::SyncWrite(SysCatalogWriter* writer) {
  if (PREDICT_FALSE(FLAGS_TEST_sys_catalog_write_rejection_percentage > 0) &&
      RandomUniformInt(1, 99) <= FLAGS_TEST_sys_catalog_write_rejection_percentage) {
    return STATUS(InternalError, "Injected random failure for testing.");
  }

  auto arena = SharedThreadSafeArena();
  auto resp = arena->NewArenaObject<tserver::WriteResponseMsg>();
  // If this is a PG write, them the pgsql write batch is not empty.
  //
  // If this is a QL write, then it is a normal sys_catalog write, so ignore writes that might
  // have filtered out all of the writes from the batch, as they were the same payload as the cow
  // objects that are backing them.
  if (writer->req().ql_write_batch().empty() && writer->req().pgsql_write_batch().empty()) {
    return Status::OK();
  }

  auto tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());
  auto latch = std::make_shared<CountDownLatch>(1);
  auto query = std::make_unique<tablet::WriteQuery>(
      writer->leader_term(), CoarseTimePoint::max(), tablet_peer().get(),
      tablet, /* rpc_context= */ nullptr, resp);
  query->set_client_request(writer->req());
  query->set_callback(tablet::MakeLatchOperationCompletionCallback(
      latch, SharedField(arena, resp)));

  tablet_peer()->WriteAsync(std::move(query));
  peer_write_count->Increment();

  {
    int num_iterations = 0;
    auto time = CoarseMonoClock::now();
    auto deadline = time + FLAGS_sys_catalog_write_timeout_ms * 1ms;
    static constexpr auto kWarningInterval = 5s;
    while (!latch->WaitUntil(std::min(deadline, time + kWarningInterval))) {
      ++num_iterations;
      const auto waited_so_far = num_iterations * kWarningInterval;
      LOG(WARNING) << "Waited for " << AsString(waited_so_far) << " for synchronous write to "
                   << "complete. Continuing to wait.";
      time = CoarseMonoClock::now();
      if (time >= deadline) {
        LOG(WARNING) << "Already waited for a total of " << ::yb::ToString(waited_so_far) << ". "
                     << "Returning a timeout from SyncWrite.";
        return STATUS_FORMAT(TimedOut, "SyncWrite timed out after $0", waited_so_far);
      }
    }
  }

  if (resp->has_error()) {
    return StatusFromPB(resp->error().status());
  }
  if (resp->per_row_errors_size() > 0) {
    for (const auto& error : resp->per_row_errors()) {
      LOG(WARNING) << "row " << error.row_index() << ": " << StatusFromPB(error.error()).ToString();
    }
    return STATUS(Corruption, "One or more rows failed to write");
  }
  return Status::OK();
}

// Schema for the unified SysCatalogTable:
//
// (entry_type, entry_id) -> metadata
//
// entry_type is a enum defined in sys_tables. It indicates
// whether an entry is a table or a tablet.
//
// entry_type is the first part of a compound key as to allow
// efficient scans of entries of only a single type (e.g., only
// scan all of the tables, or only scan all of the tablets).
//
// entry_id is either a table id or a tablet id. For tablet entries,
// the table id that the tablet is associated with is stored in the
// protobuf itself.
Schema SysCatalogTable::BuildTableSchema() {
  SchemaBuilder builder;
  CHECK_OK(builder.AddKeyColumn(kSysCatalogTableColType, DataType::INT8));
  CHECK_OK(builder.AddKeyColumn(kSysCatalogTableColId, DataType::BINARY));
  CHECK_OK(builder.AddColumn(kSysCatalogTableColMetadata, DataType::BINARY));
  return builder.Build();
}

Status SysCatalogTable::GetTableSchema(
    const TableId& table_id, const ReadHybridTime read_hybrid_time, Schema* current_schema,
    uint32_t* schema_version) {
  auto tablet = tablet_peer()->shared_tablet_maybe_null();
  if (!tablet) {
    return STATUS(ShutdownInProgress, "SysConfig is shutting down.");
  }
  ReadHybridTime read_time = read_hybrid_time ? read_hybrid_time : ReadHybridTime::Max();
  const Schema& schema = doc_read_context_->schema();
  dockv::ReaderProjection projection(schema);
  auto doc_iter = VERIFY_RESULT(tablet->NewUninitializedDocRowIterator(
      projection, read_time, /* table_id= */ "", CoarseTimePoint::max(),
      tablet::AllowBootstrappingState::kTrue));

  const auto type_col_idx = VERIFY_RESULT(schema.ColumnIndexByName(kSysCatalogTableColType));
  const auto entry_id_col_idx = VERIFY_RESULT(schema.ColumnIndexByName(kSysCatalogTableColId));
  const auto metadata_col_idx =
      VERIFY_RESULT(schema.ColumnIndexByName(kSysCatalogTableColMetadata));

  QLConditionPB cond;
  cond.set_op(QL_OP_AND);
  QLAddInt8Condition(&cond, schema.column_id(type_col_idx), QL_OP_EQUAL, SysRowEntryType::TABLE);
  docdb::DocQLScanSpec spec(schema, &cond);
  auto request_scope = VERIFY_RESULT(tablet->CreateRequestScope());
  RETURN_NOT_OK(doc_iter->Init(spec));

  bool table_schema_found = false;
  qlexpr::QLTableRow value_map;
  while (VERIFY_RESULT(doc_iter->FetchNext(&value_map))) {
    QLValue found_entry_type, entry_id, metadata;
    RETURN_NOT_OK(value_map.GetValue(schema.column_id(type_col_idx), &found_entry_type));
    SCHECK_EQ(
        SysRowEntryType(found_entry_type.int8_value()), SysRowEntryType::TABLE, Corruption,
        "Found wrong entry type");
    RETURN_NOT_OK(value_map.GetValue(schema.column_id(entry_id_col_idx), &entry_id));
    const Slice& entry_id_value = entry_id.binary_value();

    if (table_id == entry_id_value.ToBuffer()) {
      RETURN_NOT_OK(value_map.GetValue(schema.column_id(metadata_col_idx), &metadata));
      SCHECK_EQ(
          metadata.type(), InternalType::kBinaryValue, Corruption, "Found wrong metadata type");
      const Slice& binary_value = metadata.binary_value();
      const Slice& entry_id_value = entry_id.binary_value();

      SysTablesEntryPB metadata_pb;
      RETURN_NOT_OK_PREPEND(
          pb_util::ParseFromArray(&metadata_pb, binary_value.data(), binary_value.size()),
          "Unable to parse metadata field for table_id: " + entry_id_value.ToBuffer());

      RETURN_NOT_OK(SchemaFromPB(metadata_pb.schema(), current_schema));
      *schema_version = metadata_pb.version();
      VLOG(1) << "Found table_id: " << entry_id_value.ToBuffer()
              << " specific schema version from system catalog table: "
              << metadata_pb.schema().DebugString();
      table_schema_found = true;
      break;
    }
  }

  if (!table_schema_found) {
    return STATUS_FORMAT(
        NotFound, "Failed to get specific schema version for table: $0 from system catalog",
        table_id);
  }
  return Status::OK();
}

// ==================================================================
// Other methods
// ==================================================================
void SysCatalogTable::InitLocalRaftPeerPB() {
  local_peer_pb_.set_permanent_uuid(master_->fs_manager()->uuid());
  ServerRegistrationPB reg;
  CHECK_OK(master_->GetRegistration(&reg, server::RpcOnly::kTrue));
  TakeRegistration(&reg, &local_peer_pb_);
}

Status SysCatalogTable::Visit(VisitorBase* visitor) {
  TRACE_EVENT0("master", "Visitor::VisitAll");

  auto tablet = tablet_peer()->shared_tablet_maybe_null();
  if (!tablet) {
    return STATUS(ShutdownInProgress, "SysConfig is shutting down.");
  }

  auto start = CoarseMonoClock::Now();

  uint64_t count = 0;
  RETURN_NOT_OK(
      EnumerateSysCatalog(tablet.get(), doc_read_context_->schema(), visitor->entry_type(),
      [visitor, &count](const Slice& id, const Slice& data) {
    ++count;
    return visitor->Visit(id, data);
  }));

  auto duration = CoarseMonoClock::Now() - start;
  std::lock_guard metrics_lock(visitor_duration_metrics_mutex_);
  string id = Format("num_entries_with_type_$0_loaded", std::to_string(visitor->entry_type()));
  if (visitor_duration_metrics_.find(id) == visitor_duration_metrics_.end()) {
    string description = id + " metric for SysCatalogTable::Visit";
    std::unique_ptr<GaugePrototype<uint64>> counter_gauge =
        std::make_unique<OwningGaugePrototype<uint64>>(
            "server", id, description, yb::MetricUnit::kEntries, description,
            yb::MetricLevel::kInfo, yb::EXPOSE_AS_COUNTER);
    visitor_duration_metrics_[id] = metric_entity_->FindOrCreateMetric<AtomicGauge<uint64_t>>(
        std::move(counter_gauge), static_cast<uint64>(0) /* initial_value */);
  }
  visitor_duration_metrics_[id]->IncrementBy(count);

  id = Format("duration_ms_loading_entries_with_type_$0", std::to_string(visitor->entry_type()));
  if (visitor_duration_metrics_.find(id) == visitor_duration_metrics_.end()) {
    string description = id + " metric for SysCatalogTable::Visit";
    std::unique_ptr<GaugePrototype<uint64>> duration_gauge =
        std::make_unique<OwningGaugePrototype<uint64>>(
            "server", id, description, yb::MetricUnit::kMilliseconds, description,
            yb::MetricLevel::kInfo);
    visitor_duration_metrics_[id] = metric_entity_->FindOrCreateMetric<AtomicGauge<uint64_t>>(
        std::move(duration_gauge), static_cast<uint64>(0) /* initial_value */);
  }
  visitor_duration_metrics_[id]->IncrementBy(ToMilliseconds(duration));
  return Status::OK();
}

Status SysCatalogTable::ReadWithRestarts(
    const ReadRestartFn& read_fn, tablet::RequireLease require_lease,
    HybridTime* out_read_ht) const {
  ReadHybridTime read_time;
  auto tablet = tablet_peer()->shared_tablet_maybe_null();
  if (!tablet) {
    return STATUS(ShutdownInProgress, "SysConfig is shutting down.");
  }
  auto safe_ht_to_read = VERIFY_RESULT(tablet->SafeTime(require_lease));
  read_time.read = safe_ht_to_read;
  read_time.global_limit = tablet->clock()->MaxGlobalNow();
  read_time.local_limit = std::min(safe_ht_to_read, read_time.global_limit);
  auto read_restart_ht = HybridTime::kInvalid;

  do {
    if (read_restart_ht.is_valid()) {
      safe_ht_to_read = VERIFY_RESULT(tablet->SafeTime(require_lease, read_restart_ht));
      VLOG(3) << __func__ << " restarting read with ht = " << safe_ht_to_read
              << " >= " << read_restart_ht << ". Encountered read restart when reading at "
              << read_time.ToString();
      read_time = read_time.FormRestartReadHybridTime(read_restart_ht, safe_ht_to_read);
      read_restart_ht = HybridTime::kInvalid;
    }
    RETURN_NOT_OK(read_fn(read_time, &read_restart_ht));
  } while (read_restart_ht.is_valid());
  if (out_read_ht) {
    *out_read_ht = read_time.read;
  }
  return Status::OK();
}

// TODO (Sanket): Change this function to use ExtractPgYbCatalogVersionRow.
Status SysCatalogTable::ReadYsqlCatalogVersion(
    const TableId& ysql_catalog_table_id, uint64_t* catalog_version,
    uint64_t* last_breaking_version) {
  TRACE_EVENT0("master", "ReadYsqlCatalogVersion");
  return ReadYsqlDBCatalogVersionImpl(
      ysql_catalog_table_id, kInvalidOid, catalog_version, last_breaking_version,
      /*versions=*/nullptr);
}

Status SysCatalogTable::ReadYsqlDBCatalogVersion(
    const TableId& ysql_catalog_table_id, uint32_t db_oid, uint64_t* catalog_version,
    uint64_t* last_breaking_version) {
  TRACE_EVENT0("master", "ReadYsqlCatalogVersion");
  return ReadYsqlDBCatalogVersionImpl(
      ysql_catalog_table_id, db_oid, catalog_version, last_breaking_version, /*versions=*/nullptr);
}

Status SysCatalogTable::ReadYsqlAllDBCatalogVersions(
    const TableId& ysql_catalog_table_id, DbOidToCatalogVersionMap* versions,
    HybridTime* out_read_ht) {
  TRACE_EVENT0("master", "ReadYsqlAllDBCatalogVersions");
  return ReadYsqlDBCatalogVersionImpl(
      ysql_catalog_table_id, kInvalidOid, /*catalog_version=*/nullptr,
      /*last_breaking_version=*/nullptr, versions, out_read_ht);
}

Status SysCatalogTable::ReadYsqlDBCatalogVersionImpl(
    const TableId& ysql_catalog_table_id,
    uint32_t db_oid,
    uint64_t* catalog_version,
    uint64_t* last_breaking_version,
    DbOidToCatalogVersionMap* versions,
    HybridTime* out_read_ht) {
  return ReadWithRestarts(
      [this, ysql_catalog_table_id, db_oid, catalog_version, last_breaking_version, versions](
          const ReadHybridTime& read_ht, HybridTime* read_restart_ht) -> Status {
        return SysCatalogTable::ReadYsqlDBCatalogVersionImplWithReadTime(
            ysql_catalog_table_id, db_oid, read_ht, read_restart_ht, catalog_version,
            last_breaking_version, versions);
      },
      tablet::RequireLease::kTrue, out_read_ht);
}

Status SysCatalogTable::ReadYsqlDBCatalogVersionImplWithReadTime(
    const TableId& ysql_catalog_table_id,
    uint32_t db_oid,
    const ReadHybridTime& read_time,
    HybridTime* read_restart_ht,
    uint64_t* catalog_version,
    uint64_t* last_breaking_version,
    DbOidToCatalogVersionMap* versions) {
  auto read_data = VERIFY_RESULT(TableReadData(ysql_catalog_table_id, read_time));
  const auto& schema = read_data.schema();
  dockv::ReaderProjection projection(schema);
  auto tablet = tablet_peer()->shared_tablet_maybe_null();
  if (!tablet) {
    return STATUS(ShutdownInProgress, "SysConfig is shutting down.");
  }
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  // If 'versions' is set we read all rows. If 'catalog_version/last_breaking_version' are set,
  // we only read the global catalog version if db_oid is kInvalidOid, or read the per-db catalog
  // version if db_oid is valid.
  if (versions) {
    DCHECK(!catalog_version);
    DCHECK(!last_breaking_version);
    versions->clear();
  } else {
    // If no row is read below then it means version is 0 (not initialized yet).
    if (catalog_version) {
      *catalog_version = 0;
    }
    if (last_breaking_version) {
      *last_breaking_version = 0;
    }
  }

  qlexpr::QLTableRow source_row;
  ColumnId db_oid_id = VERIFY_RESULT(schema.ColumnIdByName(kDbOidColumnName));
  ColumnId version_col_id = VERIFY_RESULT(schema.ColumnIdByName(kCurrentVersionColumnName));
  ColumnId last_breaking_version_col_id =
      VERIFY_RESULT(schema.ColumnIdByName(kLastBreakingVersionColumnName));

  // Grab a RequestScope to prevent intent clean up, before we Init the iterator.
  auto request_scope = VERIFY_RESULT(tablet->CreateRequestScope());
  // We set up a QL_OP_EQUAL filter to read per-db catalog version. We don't need to set
  // up this filter to read the global catalog version.
  if (!versions && db_oid != kInvalidOid) {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(db_oid_id);
    cond.set_op(QL_OP_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(db_oid);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  } else {
    RETURN_NOT_OK(iter->InitForTableType(read_data.table_info->table_type));
  }

  while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
    auto db_oid_value = source_row.GetValue(db_oid_id);
    if (!db_oid_value) {
      return STATUS_FORMAT(Corruption, "Don't have db_oid($0) value in $1", db_oid_id, source_row);
    }
    auto version_col_value = source_row.GetValue(version_col_id);
    if (!version_col_value) {
      return STATUS_FORMAT(
          Corruption, "Don't have version($0) value in $1", version_col_id, source_row);
    }
    auto last_breaking_version_col_value = source_row.GetValue(last_breaking_version_col_id);
    if (!last_breaking_version_col_value) {
      return STATUS_FORMAT(
          Corruption, "Don't have last_breaking_version($0) value in $1",
          last_breaking_version_col_id, source_row);
    }
    if (versions) {
      // When 'versions' is set we read all rows.
      const uint32_t db_oid = db_oid_value->get().uint32_value();
      const auto current_version = static_cast<uint64_t>(version_col_value->get().int64_value());
      const auto last_breaking_version =
          static_cast<uint64_t>(last_breaking_version_col_value->get().int64_value());
      if (FLAGS_TEST_check_catalog_version_overflow) {
        CHECK_GE(static_cast<int64_t>(current_version), 0)
            << current_version << " db_oid: " << db_oid;
        CHECK_GE(static_cast<int64_t>(last_breaking_version), 0)
            << last_breaking_version << " db_oid: " << db_oid;
      }
      auto insert_result = versions->insert(
        std::make_pair(db_oid, PgCatalogVersion{
            .current_version = current_version,
            .last_breaking_version = last_breaking_version}));
      // There should not be any duplicate db_oid because it is a primary key.
      DCHECK(insert_result.second);
    } else {
      // Otherwise, we only read the global catalog version or per-db catalog version.
      if (catalog_version) {
        *catalog_version = version_col_value->get().int64_value();
      }
      if (last_breaking_version) {
        *last_breaking_version = last_breaking_version_col_value->get().int64_value();
      }
      // If db_oid is valid, we have used QL_OP_EQUAL filter to select the matching row and
      // therefore have got the per-db catalog version for database db_oid. If db_oid is
      // kInvalidOid, we want to get the global catalog version. The table pg_yb_catalog_version
      // has db_oid column as primary key in ASC order and we use the row for template1 to store
      // global catalog version. The db_oid of template1 is 1, which is the smallest db_oid.
      // Therefore we only need to read the first row to retrieve the global catalog version.
      *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
      return Status::OK();
    }
  }

  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
  return Status::OK();
}

namespace {
Result<std::pair<TablespaceId, std::optional<ReplicationInfoPB>>> TryParseTablespaceRow(
    const qlexpr::QLTableRow& source_row, ColumnId oid_col_id, ColumnId options_id) {
  // Fetch the oid.
  auto oid = source_row.GetValue(oid_col_id);
  if (!oid) {
    return STATUS(Corruption, "Could not read oid column from pg_tablespace");
  }

  // Get the tablespace id.
  const TablespaceId tablespace_id = GetPgsqlTablespaceId(oid->get().uint32_value());

  // Fetch the options specified for the tablespace.
  const auto& options = source_row.GetValue(options_id);
  if (!options) {
    return STATUS(Corruption, "Could not read spcoptions column from pg_tablespace");
  }

  VLOG(2) << "Tablespace " << tablespace_id << " -> " << options->get().DebugString();

  // If no spcoptions found, then this tablespace has no placement info
  // associated with it. Tables associated with this tablespace will not
  // have any custom placement policy.
  std::optional<ReplicationInfoPB> replication_info;
  if (!options->get().binary_value().empty()) {
    // Parse the reloptions array associated with this tablespace and construct
    // the ReplicationInfoPB. The ql_value is just the raw value read from the pg_tablespace
    // catalog table. This was stored in postgres as a text array, but processed by DocDB as
    // a binary value. So first process this binary value and convert it to text array of options.
    auto placement_options =
        VERIFY_RESULT(docdb::ExtractTextArrayFromQLBinaryValue(options.value()));

    // For upgrade safety, we only perform some basic checks here. This is because historical
    // tablespaces may not pass all our new checks, and it is no automatic way to migrate them such
    // that they do without knowing the user's intent.
    replication_info = VERIFY_RESULT(TablespaceParser::FromQLValue(
        placement_options, false /* fail_on_validation_error */));
  }
  return std::make_pair(tablespace_id, replication_info);
}
}  // namespace

Result<shared_ptr<TablespaceIdToReplicationInfoMap>> SysCatalogTable::ReadPgTablespaceInfo() {
  TRACE_EVENT0("master", "ReadPgTablespaceInfo");

  auto read_data = VERIFY_RESULT(TableReadData(kPgTablespaceTableId, ReadHybridTime()));
  const auto& schema = read_data.schema();
  dockv::ReaderProjection projection(schema);
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));
  qlexpr::QLTableRow source_row;
  ColumnId oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid"));
  ColumnId options_id = VERIFY_RESULT(schema.ColumnIdByName("spcoptions"));

  // Loop through the pg_tablespace catalog table. Each row in this table represents
  // a tablespace. Populate 'tablespace_map' with the tablespace id and corresponding
  // placement info for each tablespace encountered in this catalog table.
  auto tablespace_map = std::make_shared<TablespaceIdToReplicationInfoMap>();
  while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
    auto result = TryParseTablespaceRow(source_row, oid_col_id, options_id);
    if (!result.ok()) {
      LOG(WARNING) << "Could not parse tablespace row: " << result.status();
      continue;
    }
    auto& [tablespace_id, replication_info] = *result;
    const auto& ret = tablespace_map->emplace(tablespace_id, replication_info);
    // This map should not have already had an element associated with this
    // tablespace.
    DCHECK(ret.second);
  }

  return tablespace_map;
}

Result<PgPublicationInfoMap> SysCatalogTable::ReadPgPublicationInfo(
    const uint32_t database_oid, const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgPublicationInfo");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgPublicationOid, read_time));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kOidColumnName)).rep();
  const auto pubname_col_id = VERIFY_RESULT(schema.ColumnIdByName("pubname")).rep();
  const auto puballtables_col_id = VERIFY_RESULT(schema.ColumnIdByName("puballtables")).rep();

  dockv::ReaderProjection projection(schema, {oid_col_id, pubname_col_id, puballtables_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  PgPublicationInfoMap publication_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    SCHECK(oid_col, Corruption, "Could not read oid column from pg_publication");
    const PgOid pub_oid = oid_col->get().uint32_value();

    const auto& pubname_col = row.GetValue(pubname_col_id);
    SCHECK(pubname_col, Corruption, "Could not read pubname column from pg_publication");
    std::string pubname = pubname_col->get().string_value();

    const auto& puballtables_col = row.GetValue(puballtables_col_id);
    SCHECK(puballtables_col, Corruption, "Could not read puballtables column from pg_publication");
    const bool puballtables = puballtables_col->get().bool_value();

    VLOG(2) << "Publication oid: " << pub_oid << " pubname: " << pubname
            << " puballtables: " << puballtables;
    publication_map.emplace(pub_oid, PgPublicationInfo{std::move(pubname), puballtables});
  }

  return publication_map;
}

Result<PgPublicationToRelationOidsMap> SysCatalogTable::ReadPgPublicationRelInfo(
    const uint32_t database_oid, const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgPublicationRelInfo");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgPublicationRelOid, read_time));
  const auto& schema = read_data.schema();

  const auto prpubid_col_id = VERIFY_RESULT(schema.ColumnIdByName("prpubid")).rep();
  const auto prrelid_col_id = VERIFY_RESULT(schema.ColumnIdByName("prrelid")).rep();

  dockv::ReaderProjection projection(schema, {prpubid_col_id, prrelid_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  PgPublicationToRelationOidsMap publication_relations_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& prpubid_col = row.GetValue(prpubid_col_id);
    SCHECK(prpubid_col, Corruption, "Could not read prpubid column from pg_publication_rel");
    const PgOid pub_oid = prpubid_col->get().uint32_value();

    const auto& prrelid_col = row.GetValue(prrelid_col_id);
    SCHECK(prrelid_col, Corruption, "Could not read prrelid column from pg_publication_rel");
    const PgOid relation_oid = prrelid_col->get().uint32_value();

    VLOG(2) << "Publication oid: " << pub_oid << " member relation oid: " << relation_oid;
    publication_relations_map[pub_oid].push_back(relation_oid);
  }

  return publication_relations_map;
}

Result<PgParentToChildRelationOidsMap> SysCatalogTable::ReadPgInheritsInfo(
    const uint32_t database_oid, const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgInheritsInfo");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgInheritsTableOid, read_time));
  const auto& schema = read_data.schema();

  const auto inhrelid_col_id = VERIFY_RESULT(schema.ColumnIdByName("inhrelid")).rep();
  const auto inhparent_col_id = VERIFY_RESULT(schema.ColumnIdByName("inhparent")).rep();

  dockv::ReaderProjection projection(schema, {inhrelid_col_id, inhparent_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  PgParentToChildRelationOidsMap children_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& inhrelid_col = row.GetValue(inhrelid_col_id);
    SCHECK(inhrelid_col, Corruption, "Could not read inhrelid column from pg_inherits");
    const PgOid child_oid = inhrelid_col->get().uint32_value();

    const auto& inhparent_col = row.GetValue(inhparent_col_id);
    SCHECK(inhparent_col, Corruption, "Could not read inhparent column from pg_inherits");
    const PgOid parent_oid = inhparent_col->get().uint32_value();

    VLOG(2) << "Relation oid: " << parent_oid << " child relation oid: " << child_oid;
    children_map[parent_oid].push_back(child_oid);
  }

  return children_map;
}

Status SysCatalogTable::ReadTablespaceInfoFromPgYbTablegroup(
    const uint32_t database_oid,
    bool is_colocated_database,
    TableToTablespaceIdMap *table_tablespace_map) {
  TRACE_EVENT0("master", "ReadTablespaceInfoFromPgYbTablegroup");

  if (!table_tablespace_map)
    return STATUS(InternalError, "tablegroup_tablespace_map not initialized");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgYbTablegroupTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto tablespace_col_id = VERIFY_RESULT(schema.ColumnIdByName("grptablespace")).rep();

  dockv::ReaderProjection projection(schema, {oid_col_id, tablespace_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  qlexpr::QLTableRow source_row;

  // Loop through the pg_yb_tablegroup catalog table. Each row in this table represents
  // a tablegroup. Populate 'table_tablespace_map' with the tablegroup id and corresponding
  // tablespace id for each tablegroup

  while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
    // Fetch the tablegroup oid.
    const auto tablegroup_oid_col = source_row.GetValue(oid_col_id);
    if (!tablegroup_oid_col) {
      return STATUS(Corruption, "Could not read oid column from pg_yb_tablegroup");
    }
    const uint32_t tablegroup_oid = tablegroup_oid_col->get().uint32_value();

    // Fetch the tablespace oid.
    const auto& tablespace_oid_col = source_row.GetValue(tablespace_col_id);
    if (!tablespace_oid_col) {
      return STATUS(Corruption, "Could not read grptablespace column from pg_yb_tablegroup");
    }
    const uint32_t tablespace_oid = tablespace_oid_col->get().uint32_value();

    const TablegroupId tablegroup_id = GetPgsqlTablegroupId(database_oid, tablegroup_oid);
    const TableId parent_table_id = is_colocated_database
                                        ? GetColocationParentTableId(tablegroup_id)
                                        : GetTablegroupParentTableId(tablegroup_id);
    std::optional<TablespaceId> tablespace_id = std::nullopt;

    // If no valid tablespace found, then this tablegroup has no placement info
    // associated with it. Tables associated with this tablegroup will not
    // have any custom placement policy.
    if (tablespace_oid != kInvalidOid) {
      tablespace_id = GetPgsqlTablespaceId(tablespace_oid);
    }
    VLOG(2) << "Tablegroup oid: " << tablegroup_oid << " Tablespace oid: " << tablespace_oid;

    const auto& ret = table_tablespace_map->emplace(parent_table_id, tablespace_id);
    // This map should not have already had an element associated with this
    // tablegroup.
    DCHECK(ret.second);
  }
  return Status::OK();
}

Status SysCatalogTable::ReadPgClassInfo(
    const uint32_t database_oid,
    const bool is_colocated_database,
    TableToTablespaceIdMap* table_to_tablespace_map) {

  TRACE_EVENT0("master", "ReadPgClass");

  if (!table_to_tablespace_map) {
    return STATUS(InternalError, "table_to_tablespace_map not initialized");
  }

  const tablet::TabletPtr tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgClassTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto relname_col_id = VERIFY_RESULT(schema.ColumnIdByName("relname")).rep();
  const auto tablespace_col_id = VERIFY_RESULT(schema.ColumnIdByName("reltablespace")).rep();
  const auto relkind_col_id = VERIFY_RESULT(schema.ColumnIdByName("relkind")).rep();
  const auto relfilenode_col_id = VERIFY_RESULT(schema.ColumnIdByName("relfilenode")).rep();

  std::vector<ColumnIdRep> col_ids = {
      oid_col_id, relname_col_id, tablespace_col_id, relkind_col_id, relfilenode_col_id};

  ColumnIdRep reloptions_col_id = -1;
  if (is_colocated_database) {
    VLOG(5) << "Scanning pg_class for colocated database oid " << database_oid;
    reloptions_col_id = VERIFY_RESULT(schema.ColumnIdByName("reloptions")).rep();
    col_ids.push_back(reloptions_col_id);
  }

  dockv::ReaderProjection projection(schema, col_ids);

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(tablet->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(oid_col_id);
    cond.set_op(QL_OP_GREATER_THAN_EQUAL);
    // All rows in pg_class table with oid less than kPgFirstNormalObjectId correspond to system
    // catalog tables. They can be skipped, as tablespace information is relevant only for user
    // created tables.
    cond.add_operands()->mutable_value()->set_uint32_value(kPgFirstNormalObjectId);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  qlexpr::QLTableRow row;
  // pg_class table contains a row for every database object (tables/indexes/
  // composite types etc). Each such row contains a lot of information about the
  // database object itself. But here, we are trying to fetch table->tablespace
  // information. We iterate through every row in the catalog table and try to build
  // the table/index->placement info.
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    // Process the oid of this table/index.
    const auto& oid_col = row.GetValue(oid_col_id);
    if (!oid_col) {
      return STATUS(Corruption, "Could not read oid column from pg_class");
    }
    const uint32_t oid = oid_col->get().uint32_value();

    const auto& relname_col = row.GetValue(relname_col_id);
    const std::string table_name = relname_col->get().string_value();

    // Skip rows that pertain to relation types that do not have use for tablespaces.
    const auto& relkind_col = row.GetValue(relkind_col_id);
    if (!relkind_col) {
      return STATUS(
          Corruption, "Could not read relkind column from pg_class for oid " + std::to_string(oid));
    }

    const char relkind = relkind_col->get().int8_value();
    // From PostgreSQL docs: r = ordinary table, i = index, S = sequence, t = TOAST table,
    // v = view, m = materialized view, c = composite type, f = foreign table,
    // p = partitioned table, I = partitioned index
    if (relkind != 'r' && relkind != 'i' && relkind != 'p' && relkind != 'I' && relkind != 'm') {
      // This database object is not a table/index/partitioned table/partitioned index/
      // materialized view.
      // Skip this.
      continue;
    }

    // Process the tablespace oid for this table/index.
    const auto& tablespace_oid_col = row.GetValue(tablespace_col_id);
    if (!tablespace_oid_col) {
      return STATUS(Corruption, "Could not read tablespace column from pg_class");
    }

    const uint32 tablespace_oid = tablespace_oid_col->get().uint32_value();

    std::optional<TablespaceId> tablespace_id = std::nullopt;
    // If the tablespace oid is kInvalidOid then it means this table was created
    // without a custom tablespace and its properties just default to cluster level
    // policies.
    if (tablespace_oid != kInvalidOid) {
      tablespace_id = GetPgsqlTablespaceId(tablespace_oid);
    }

    // Process the relfilenode of this table/index.
    const auto& relfilenode_col = row.GetValue(relfilenode_col_id);
    if (!relfilenode_col) {
      return STATUS(Corruption, "Could not read oid column from pg_class");
    }
    const uint32_t relfilenode_oid = relfilenode_col->get().uint32_value();

    TableId table_id;
    // If the relfilenode oid is not valid, use the pg table OID to construct
    // the table id. Otherwise, this may be a rewritten table, so use the
    // relfilenode to construct the table id.
    if (relfilenode_oid == kInvalidOid) {
      table_id = GetPgsqlTableId(database_oid, oid);
    } else {
      table_id = GetPgsqlTableId(database_oid, relfilenode_oid);
    }

    auto table_info = master_->catalog_manager()->GetTableInfo(table_id);

    if (!table_info) {
      // Some relations (eg: primary key indexes) may exist in pg_class but not in
      // YugaByte's catalog manager. So, we skip them here.
      continue;
    }

    VLOG(1) << "Table { uuid: " << table_id << ", name: " << table_name << " }"
            << " has tablespace oid " << tablespace_oid;
    const auto& ret = table_to_tablespace_map->emplace(table_id, tablespace_id);
    // The map should not have a duplicate entry with the same oid.
    DCHECK(ret.second);
  }
  return Status::OK();
}

Status SysCatalogTable::ScanPgClass(
    const PgTableReadData& read_data, const std::vector<std::string>& column_names,
    const std::function<void(PgOid oid, const std::vector<const QLValuePB*>& values)>& callback) {
  const auto& schema = read_data.schema();
  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kOidColumnName)).rep();
  std::vector<ColumnIdRep> col_ids{oid_col_id};
  for (const auto& column_name : column_names) {
    col_ids.push_back(VERIFY_RESULT(schema.ColumnIdByName(column_name)).rep());
  }

  dockv::ReaderProjection projection(schema, col_ids);
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);

    RETURN_NOT_OK(iter->Init(spec));
  }

  qlexpr::QLTableRow row;
  std::vector<const QLValuePB*> values(column_names.size());
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    SCHECK(oid_col, Corruption, "Could not read oid column from pg_class");
    for (size_t i = 0; i != column_names.size(); ++i) {
      const auto& value = row.GetValue(col_ids[i + 1]);
      SCHECK(value, Corruption, "Could not read " + column_names[i] + " column from pg_class");
      values[i] = &value->get();
    }
    callback(oid_col->get().uint32_value(), values);
  }
  return Status::OK();
}

Result<PgOidToOidMap> SysCatalogTable::ReadPgClassColumnWithOidValueMap(
    const PgOid database_oid, const string& column_name, const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgClassColumnWithOidValueMap");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgClassTableOid, read_time));
  const auto& schema = read_data.schema();

  const auto result_col_idx = VERIFY_RESULT(schema.ColumnIndexByName(column_name));
  const auto result_col_type = schema.column(result_col_idx).type()->main();
  SCHECK_FORMAT(result_col_type == DataType::UINT32, Corruption,
                "Invalid $0 column type: $1", column_name, result_col_type);

  // pg_class table contains a row for every database object (tables/indexes/
  // composite types etc). Each such row contains a lot of information about the
  // database object itself. But here, we are trying to fetch table->'column_name'
  // (e.g. table->relnamespace) information only.
  PgOidToOidMap result_oid_map;
  RETURN_NOT_OK(ScanPgClass(
      read_data, {column_name}, [&](PgOid oid, const std::vector<const QLValuePB*>& values) {
        const PgOid result_oid = values[0]->uint32_value();
        VLOG(1) << "oid: " << oid << " Column: " << column_name << " Result oid: " << result_oid;
        result_oid_map.insert({oid, result_oid});
      }));

  return result_oid_map;
}

Result<PgOidToRelfilenodeAndReplidentMap> SysCatalogTable::ReadPgClassRelfilenodesAndReplidents(
    const PgOid database_oid, const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgClassRelfilenodesAndReplidents");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgClassTableOid, read_time));
  PgOidToRelfilenodeAndReplidentMap result;
  RETURN_NOT_OK(ScanPgClass(
      read_data, {"relfilenode", "relreplident"},
      [&result](PgOid oid, const std::vector<const QLValuePB*>& values) {
        result.emplace(
            oid, PgRelfilenodeAndReplident{
                     .relfilenode = values[0]->uint32_value(),
                     .relreplident = static_cast<char>(values[1]->int8_value())});
      }));
  return result;
}

Result<PgOid> SysCatalogTable::ReadPgClassColumnWithOidValue(
    const PgOid database_oid, const PgOid table_oid, const string& column_name,
    const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgClassColumnWithOidValue");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgClassTableOid, read_time));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kOidColumnName)).rep();
  const auto result_col_idx = VERIFY_RESULT(schema.ColumnIndexByName(column_name));
  const auto result_col_id = schema.column_id(result_col_idx).rep();
  const auto result_col_type = schema.column(result_col_idx).type()->main();
  SCHECK_FORMAT(result_col_type == DataType::UINT32, Corruption,
                "Invalid $0 column type: $1", column_name, result_col_type);

  dockv::ReaderProjection projection(schema, {oid_col_id, result_col_id});
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(oid_col_id);
    cond.set_op(QL_OP_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(table_oid);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  // pg_class table contains a row for every database object (tables/indexes/
  // composite types etc). Each such row contains a lot of information about the
  // database object itself. But here, we are trying to fetch table->relnamespace
  // information only.
  PgOid oid = kInvalidOid;
  qlexpr::QLTableRow row;
  if (VERIFY_RESULT(iter->FetchNext(&row))) {
    // Process the relnamespace oid for this table/index.
    const auto& result_oid_col = row.GetValue(result_col_id);
    SCHECK(result_oid_col, Corruption, "Could not read " + column_name + " column from pg_class");
    oid = result_oid_col->get().uint32_value();
    VLOG(1) << "Table oid: " << table_oid << " Column " << column_name << " oid: " << oid;
  }

  return oid;
}

Result<bool> SysCatalogTable::ReadPgIndexBoolColumn(
    const PgOid database_oid, const PgOid index_oid, const string& column_name,
    const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgIndexBoolColumn");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgIndexTableOid, read_time));
  const auto& schema = read_data.schema();

  const auto indexrelid_col_id = VERIFY_RESULT(schema.ColumnIdByName("indexrelid")).rep();
  const auto result_col_idx = VERIFY_RESULT(schema.ColumnIndexByName(column_name));
  const auto result_col_id = schema.column_id(result_col_idx).rep();

  dockv::ReaderProjection projection(schema, {indexrelid_col_id, result_col_id});
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(indexrelid_col_id);
    cond.set_op(QL_OP_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(index_oid);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  bool value = false;
  qlexpr::QLTableRow row;
  if (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& result_col = row.GetValue(result_col_id);
    SCHECK(result_col, Corruption, "Could not read " + column_name + " column from pg_index");
    value = result_col->get().bool_value();
  }

  return value;
}

Result<PgOidToStringMap> SysCatalogTable::ReadPgNamespaceNspnameMap(const PgOid database_oid) {
  TRACE_EVENT0("master", "ReadPgNamespaceNspnameMap");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgNamespaceTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto nspname_col_id = VERIFY_RESULT(schema.ColumnIdByName("nspname")).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, nspname_col_id});
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);
    RETURN_NOT_OK(iter->Init(spec));
  }

  PgOidToStringMap nspname_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    SCHECK(oid_col, Corruption, "Could not read oid column from pg_class");
    const PgOid oid = oid_col->get().uint32_value();

    // Process the nspname string for this relnamespace.
    const auto& nspname_col = row.GetValue(nspname_col_id);
    SCHECK(nspname_col, Corruption, "Could not read nspname column from pg_namespace");

    const string nspname = nspname_col->get().string_value();
    VLOG(1) << "relnamespace oid: " << oid << " nspname: " << nspname;
    SCHECK_FORMAT(
        !nspname.empty(), IllegalState, "Not found or empty nspname for relnamespace oid $0", oid);

    nspname_map.insert({oid, nspname});
  }

  return nspname_map;
}

Result<string> SysCatalogTable::ReadPgNamespaceNspname(const PgOid database_oid,
                                                       const PgOid relnamespace_oid,
                                                       const ReadHybridTime& read_time) {
  TRACE_EVENT0("master", "ReadPgNamespaceNspname");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgNamespaceTableOid, read_time));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto nspname_col_id = VERIFY_RESULT(schema.ColumnIdByName("nspname")).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, nspname_col_id});
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(oid_col_id);
    cond.set_op(QL_OP_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(relnamespace_oid);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  string name;
  qlexpr::QLTableRow row;
  if (VERIFY_RESULT(iter->FetchNext(&row))) {
    // Process the nspname string for this relnamespace.
    const auto& nspname_col = row.GetValue(nspname_col_id);
    SCHECK(nspname_col, Corruption, "Could not read nspname column from pg_namespace");
    name = nspname_col->get().string_value();
    VLOG(1) << "relnamespace oid: " << relnamespace_oid << " nspname: " << name;
  }

  SCHECK_FORMAT(
      !name.empty(), IllegalState, "Not found or empty nspname for relnamespace oid $0",
      relnamespace_oid);
  return name;
}

Result<std::unordered_map<string, uint32_t>> SysCatalogTable::ReadPgAttNameTypidMap(
    const uint32_t database_oid, const uint32_t table_oid) {
  TRACE_EVENT0("master", "ReadPgAttNameTypidMap");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgAttributeTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto attrelid_col_id = VERIFY_RESULT(schema.ColumnIdByName("attrelid")).rep();
  const auto attnum_col_id = VERIFY_RESULT(schema.ColumnIdByName("attnum")).rep();
  const auto attname_col_id = VERIFY_RESULT(schema.ColumnIdByName("attname")).rep();
  const auto atttypid_col_id = VERIFY_RESULT(schema.ColumnIdByName("atttypid")).rep();

  dockv::ReaderProjection projection(
      schema, {attrelid_col_id, attnum_col_id, attname_col_id, atttypid_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(attrelid_col_id);
    cond.set_op(QL_OP_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(table_oid);
    const dockv::KeyEntryValues empty_key_components;
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  std::unordered_map<string, uint32_t> type_oid_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& attnum_col = row.GetValue(attnum_col_id);

    if (!attnum_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read attnum column from pg_attribute for attrelid $0:", table_oid);
    }

    if (attnum_col->get().int16_value() < 0) {
      // Ignore system columns.
      VLOG(1) << "Ignoring system column (attnum = " << attnum_col->get().int16_value()
              << ") for attrelid: " << table_oid;
      continue;
    }

    const auto& attname_col = row.GetValue(attname_col_id);
    const auto& atttypid_col = row.GetValue(atttypid_col_id);

    if (!attname_col || !atttypid_col) {
      std::string corrupted_col = !attname_col ? "attname" : "atttypid";
      return STATUS_FORMAT(
          Corruption,
          "Could not read $0 column from pg_attribute for attrelid: $1 database_oid: $2",
          corrupted_col, table_oid, database_oid);
    }
    string attname = attname_col->get().string_value();
    uint32_t atttypid = atttypid_col->get().uint32_value();

    if (atttypid == kPgInvalidOid) {
      // Ignore dropped columns.
      VLOG(1) << "Ignoring dropped column " << attname << " (atttypid = 0)"
              << " for attrelid: " << table_oid;
      continue;
    }

    type_oid_map[attname] = atttypid;
    VLOG(1) << "attrelid: " << table_oid << " attname: " << attname << " atttypid: " << atttypid;
  }
  return type_oid_map;
}

Result<std::unordered_map<uint32_t, string>> SysCatalogTable::ReadPgEnum(
    const uint32_t database_oid, uint32_t type_oid) {
  TRACE_EVENT0("master", "ReadPgEnum");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgEnumTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto enumtypid_col_id = VERIFY_RESULT(schema.ColumnIdByName("enumtypid")).rep();
  const auto enumlabel_col_id = VERIFY_RESULT(schema.ColumnIdByName("enumlabel")).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, enumtypid_col_id, enumlabel_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);
    RETURN_NOT_OK(iter->Init(spec));
  }

  std::unordered_map<uint32_t, string> enumlabel_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    const auto& enumtypid_col = row.GetValue(enumtypid_col_id);
    const auto& enumlabel_col = row.GetValue(enumlabel_col_id);

    if (!oid_col || !enumlabel_col || !enumtypid_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read a column from pg_enum for database id $0:", database_oid);
    }
    uint32_t oid = oid_col->get().uint32_value();
    uint32_t enumtypid = enumtypid_col->get().uint32_value();
    string enumlabel = enumlabel_col->get().string_value();

    if (type_oid != kPgInvalidOid && type_oid != enumtypid) {
      continue;
    }
    enumlabel_map[oid] = enumlabel;
    VLOG(1) << "Database oid: " << database_oid << " enum oid: " << oid
            << " enumlabel: " << enumlabel;
  }
  return enumlabel_map;
}

Result<std::unordered_map<uint32_t, PgTypeInfo>> SysCatalogTable::ReadPgTypeInfo(
    const uint32_t database_oid, vector<uint32_t>* type_oids) {
  TRACE_EVENT0("master", "ReadPgTypeInfo");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgTypeTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto typtype_col_id = VERIFY_RESULT(schema.ColumnIdByName("typtype")).rep();
  const auto typbasetype_col_id = VERIFY_RESULT(schema.ColumnIdByName("typbasetype")).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, typtype_col_id, typbasetype_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(oid_col_id);
    cond.set_op(QL_OP_IN);
    std::ranges::sort(*type_oids);
    auto seq_value = cond.add_operands()->mutable_value()->mutable_list_value();
    for (auto const type_oid : *type_oids) {
      seq_value->add_elems()->set_uint32_value(type_oid);
    }

    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  std::unordered_map<uint32_t, PgTypeInfo> type_oid_info_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    const auto& typtype_col = row.GetValue(typtype_col_id);
    const auto& typbasetype_col = row.GetValue(typbasetype_col_id);

    if (!oid_col || !typtype_col || !typbasetype_col) {
      std::string corrupted_col;
      if (!oid_col) {
        corrupted_col = "oid";
      } else if (!typtype_col) {
        corrupted_col = "typtype";
      } else {
        corrupted_col = "typbasetype";
      }
      return STATUS_FORMAT(
          Corruption,
          "Could not read $0 column from pg_attribute for databaseoid: $1:", corrupted_col,
          database_oid);
    }

    const uint32_t oid = oid_col->get().uint32_value();
    const char typtype = typtype_col->get().int8_value();
    const uint32_t typbasetype = typbasetype_col->get().uint32_value();

    type_oid_info_map.insert({oid, PgTypeInfo(typtype, typbasetype)});

    VLOG(1) << "oid: " << oid << " typtype: " << typtype << " typbasetype: " << typbasetype;
  }
  return type_oid_info_map;
}

Result<uint32_t> SysCatalogTable::ReadPgYbTablegroupOid(const uint32_t database_oid,
                                                        const string& tg_grpname) {
  TRACE_EVENT0("master", "ReadPgYbTablegroupOid");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgYbTablegroupTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto grpname_col_id = VERIFY_RESULT(schema.ColumnIdByName("grpname")).rep();

  dockv::ReaderProjection projection(schema, {oid_col_id, grpname_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  qlexpr::QLTableRow source_row;

  while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
    // Fetch the tablegroup grpname.
    const auto& tablegroup_grpname = source_row.GetValue(grpname_col_id);
    if (!tablegroup_grpname) {
      return STATUS(Corruption, "Could not read grpname column from pg_yb_tablegroup");
    }
    const string& grpname = tablegroup_grpname->get().string_value();

    // Fetch the tablegroup oid.
    const auto& tablegroup_oid = source_row.GetValue(oid_col_id);
    if (!tablegroup_oid) {
      return STATUS(Corruption, "Could not read oid column from pg_yb_tablegroup");
    }
    const uint32_t oid = tablegroup_oid->get().uint32_value();

    if (tg_grpname == grpname) return oid;
  }

  // Cannot find default tablegroup in pg_yb_tablegroup.
  return kPgInvalidOid;
}

Result<MaxOidPerSpace> SysCatalogTable::ReadHighestPreservableOids(uint32_t database_oid) {
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  LongOperationTracker long_operation_tracker("ReadHighestPreservableOids", 3s);

  // XCluster needs to be able preserve OIDs for pg_enum, pg_type, and pg_class; pg_class's
  // relfilenodes needs to be kept distinct from its OIDs so we include those as well.
  const std::vector<uint32_t> table_oids = {kPgEnumTableOid, kPgTypeTableOid, kPgClassTableOid};
  MaxOidPerSpace maximum_oids;
  for (const auto table_oid : table_oids) {
    auto read_data = VERIFY_RESULT(TableReadData(database_oid, table_oid, ReadHybridTime()));
    const auto& schema = read_data.schema();

    dockv::ReaderProjection projection;
    const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
    const bool relfilenode_present = table_oid == kPgClassTableOid;
    const auto relfilenode_col_id =
        relfilenode_present ? VERIFY_RESULT(schema.ColumnIdByName("relfilenode")).rep() : 0;
    if (relfilenode_present) {
      projection.Init(schema, {oid_col_id, relfilenode_col_id});
    } else {
      projection.Init(schema, {oid_col_id});
    }

    auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
    {
      // We are doing a full table scan in the forward direction here because there is no index for
      // relfilenode.
      docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);
      RETURN_NOT_OK(iter->Init(spec));
    }

    qlexpr::QLTableRow row;
    while (VERIFY_RESULT(iter->FetchNext(&row))) {
      const auto& oid_col = row.GetValue(oid_col_id);
      SCHECK(
          oid_col, IllegalState,
          "Could not read oid column from table ID $0 from database ID $1:", read_data.table_id,
          database_oid);
      maximum_oids.UpdateWithOid(oid_col->get().uint32_value());
      if (!relfilenode_present) {
        continue;
      }
      const auto& relfilenode_col = row.GetValue(relfilenode_col_id);
      SCHECK(
          relfilenode_col, IllegalState,
          "Could not read relfilenode column from table ID $0 from database ID $1:",
          read_data.table_id, database_oid);
      maximum_oids.UpdateWithOid(relfilenode_col->get().uint32_value());
    }
  }
  return maximum_oids;
}

Result<DbOidVersionToMessageListMap>
SysCatalogTable::ReadYsqlCatalogInvalationMessages() {
  if (RandomActWithProbability(FLAGS_TEST_simulate_catalog_message_read_failure)) {
    return STATUS(InternalError, "Injected pg_yb_invalidation_messages read failure for testing.");
  }

  TRACE_EVENT0("master", "ReadYsqlCatalogInvalationMessages");
  DbOidVersionToMessageListMap messages;
  RETURN_NOT_OK(ReadWithRestarts(
      [this, &messages](
          const ReadHybridTime& read_ht, HybridTime* read_restart_ht) -> Status {
        return SysCatalogTable::ReadYsqlCatalogInvalationMessagesImpl(
            read_ht, read_restart_ht, messages);
      }));
  return messages;
}

Status SysCatalogTable::ReadYsqlCatalogInvalationMessagesImpl(
    const ReadHybridTime& read_time,
    HybridTime* read_restart_ht,
    DbOidVersionToMessageListMap& messages) {

  auto read_data = VERIFY_RESULT(TableReadData(kTemplate1Oid, kPgYbInvalidationMessagesTableOid,
                                 read_time));
  const auto& schema = read_data.schema();
  auto tablet = tablet_peer()->shared_tablet_maybe_null();
  SCHECK(tablet, ShutdownInProgress, "SysConfig is shutting down.");
  messages.clear();
  const auto db_oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kDbOidColumnName)).rep();
  const auto current_version_col_id = VERIFY_RESULT(
      schema.ColumnIdByName(kCurrentVersionColumnName)).rep();
  const auto messages_col_id = VERIFY_RESULT(schema.ColumnIdByName(kMessagesColumnName)).rep();

  dockv::ReaderProjection projection(schema, {db_oid_col_id, current_version_col_id,
                                              messages_col_id});
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  auto iter = VERIFY_RESULT(read_data.NewIterator(projection));

  qlexpr::QLTableRow source_row;

  // Loop through the pg_yb_invalidation_messages catalog table. Each row in this table represents
  // a list of invalidation messages associated with a pair of (db_oid, current_version).
  // Populate 'messages' with (db_oid, current_version, messages).
  while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
    // Fetch the db_oid.
    const auto db_oid_col = source_row.GetValue(db_oid_col_id);
    SCHECK(db_oid_col, IllegalState, "Could not read db_oid from pg_yb_invalidation_messages");
    const uint32_t db_oid = db_oid_col->get().uint32_value();

    // Fetch the current_version.
    const auto& current_version_col = source_row.GetValue(current_version_col_id);
    SCHECK(
        current_version_col, IllegalState,
        "Could not read current_version from pg_yb_invalidation_messages");
    const auto current_version = static_cast<uint64_t>(current_version_col->get().int64_value());

    // Fetch the messages.
    const auto& messages_col = source_row.GetValue(messages_col_id);
    SCHECK(messages_col, IllegalState, "Could not read messages from pg_yb_invalidation_messages");
    const std::optional<std::string> message_list =
        messages_col->get().has_binary_value()
            ? std::optional<std::string>(
                  static_cast<std::string>(messages_col->get().binary_value()))
            : std::nullopt;
    auto insert_result =
        messages.insert(std::make_pair(std::make_pair(db_oid, current_version), message_list));
    // There should not be any duplicate (db_oid, current_version) because it is a primary key.
    DCHECK(insert_result.second);
  }
  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
  return Status::OK();
}

Status SysCatalogTable::WriteBatchIfNeeded(size_t max_batch_bytes,
                                           size_t rows_so_far,
                                           int64_t leader_term,
                                           std::unique_ptr<SysCatalogWriter>& writer,
                                           size_t& total_bytes,
                                           size_t& batch_count) {
  // Break up the write into batches of roughly the same serialized size in order to avoid
  // uncontrolled large network writes.
  // ByteSizeLong is an expensive calculation so do not perform it each time.
  if (max_batch_bytes == 0 || (rows_so_far % 128) != 0) {
    return Status::OK();
  }
  auto batch_bytes = writer->req().SpaceUsedLong();
  if (batch_bytes > max_batch_bytes) {
    RETURN_NOT_OK(SyncWrite(writer.get()));

    total_bytes += batch_bytes;
    ++batch_count;
    LOG(INFO) << "WriteBatchIfNeeded: Batch# " << batch_count << " wrote "
              << writer->req().pgsql_write_batch_size() << " rows with "
              << HumanizeBytes(batch_bytes) << " bytes";

    writer = NewWriter(leader_term);
  }
  return Status::OK();
}

Status SysCatalogTable::FinishWrite(std::unique_ptr<SysCatalogWriter>& writer,
                                    size_t& total_bytes,
                                    size_t& batch_count) {
  if (writer->req().pgsql_write_batch_size() > 0) {
    RETURN_NOT_OK(SyncWrite(writer.get()));
    auto batch_bytes = writer->req().SpaceUsedLong();
    total_bytes += batch_bytes;
    ++batch_count;
    LOG(INFO) << "FinishWrite: Batch# " << batch_count << " wrote "
              << writer->req().pgsql_write_batch_size() << " rows with "
              << HumanizeBytes(batch_bytes) << " bytes";
  }
  return Status::OK();
}

Status SysCatalogTable::CopyPgsqlTables(
    const vector<TableId>& source_table_ids, const vector<TableId>& target_table_ids,
    const int64_t leader_term) {
  TRACE_EVENT0("master", "CopyPgsqlTables");

  std::unique_ptr<SysCatalogWriter> writer = NewWriter(leader_term);

  RSTATUS_DCHECK_EQ(
      source_table_ids.size(), target_table_ids.size(), InvalidArgument,
      "size mismatch between source tables and target tables");

  size_t batch_count = 0, rows_so_far = 0, total_bytes = 0;
  const tablet::TabletPtr tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());
  const auto* meta = tablet->metadata();
  for (size_t i = 0; i < source_table_ids.size(); ++i) {
    auto& source_table_id = source_table_ids[i];
    auto& target_table_id = target_table_ids[i];

    const std::shared_ptr<tablet::TableInfo> source_table_info =
        VERIFY_RESULT(meta->GetTableInfo(source_table_id));
    const std::shared_ptr<tablet::TableInfo> target_table_info =
        VERIFY_RESULT(meta->GetTableInfo(target_table_id));
    dockv::ReaderProjection source_projection(source_table_info->schema());
    std::unique_ptr<docdb::YQLRowwiseIteratorIf> iter = VERIFY_RESULT(
        tablet->NewRowIterator(source_projection, {}, source_table_id));
    qlexpr::QLTableRow source_row;

    while (VERIFY_RESULT(iter->FetchNext(&source_row))) {
      RETURN_NOT_OK(writer->InsertPgsqlTableRow(
          source_table_info->schema(), source_row, target_table_id, target_table_info->schema(),
          target_table_info->schema_version, true /* is_upsert */));

      ++rows_so_far;
      RETURN_NOT_OK(WriteBatchIfNeeded(FLAGS_copy_tables_batch_bytes, rows_so_far, leader_term,
                                       writer, total_bytes, batch_count));
    }
  }
  RETURN_NOT_OK(FinishWrite(writer, total_bytes, batch_count));

  LOG(INFO) << "CopyPgsqlTables: Copied total " << rows_so_far << " rows, total "
            << HumanizeBytes(total_bytes) << " bytes in " << batch_count << " batches";
  return Status::OK();
}

Status SysCatalogTable::DeleteAllYsqlCatalogTableRows(const std::vector<TableId>& table_ids,
                                                      int64_t leader_term) {
  TRACE_EVENT0("master", "DeleteAllYsqlCatalogTableRows");

  std::unique_ptr<SysCatalogWriter> writer = NewWriter(leader_term);

  size_t batch_count = 0, rows_so_far = 0, total_bytes = 0;
  const tablet::TabletPtr tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());
  const auto* meta = tablet->metadata();
  for (const auto& table_id : table_ids) {
    const std::shared_ptr<tablet::TableInfo> table_info =
        VERIFY_RESULT(meta->GetTableInfo(table_id));
    dockv::ReaderProjection projection(table_info->schema());
    std::unique_ptr<docdb::YQLRowwiseIteratorIf> iter = VERIFY_RESULT(
        tablet->NewRowIterator(projection, {}, table_id));
    qlexpr::QLTableRow row;

    while (VERIFY_RESULT(iter->FetchNext(&row))) {
      RETURN_NOT_OK(writer->DeleteYsqlTableRow(table_info->schema(), row, table_id,
                                               table_info->schema_version));

      ++rows_so_far;
      RETURN_NOT_OK(WriteBatchIfNeeded(FLAGS_delete_systable_rows_batch_bytes, rows_so_far,
                                       leader_term, writer, total_bytes, batch_count));
    }
  }
  RETURN_NOT_OK(FinishWrite(writer, total_bytes, batch_count));

  LOG(INFO) << "DeleteAllYsqlCatalogTableRows: Deleted total " << rows_so_far << " rows, total "
            << HumanizeBytes(total_bytes) << " bytes in " << batch_count << " batches";
  return Status::OK();
}

Status SysCatalogTable::DeleteYsqlSystemTable(const string& table_id, int64_t term) {
  tablet::ChangeMetadataRequestPB change_req;
  change_req.set_tablet_id(kSysCatalogTabletId);
  change_req.set_remove_table_id(table_id);
  return tablet::SyncReplicateChangeMetadataOperation(&change_req, tablet_peer().get(), term);
}

const Schema& SysCatalogTable::schema() {
  return doc_read_context_->schema();
}

const docdb::DocReadContext& SysCatalogTable::doc_read_context() {
  return *doc_read_context_;
}

Status SysCatalogTable::FetchDdlLog(google::protobuf::RepeatedPtrField<DdlLogEntryPB>* entries) {
  auto tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());

  return EnumerateSysCatalog(
      tablet.get(), doc_read_context_->schema(), SysRowEntryType::DDL_LOG_ENTRY,
      [entries](const Slice& id, const Slice& data) -> Status {
    *entries->Add() = VERIFY_RESULT(pb_util::ParseFromSlice<DdlLogEntryPB>(data));
    return Status::OK();
  });
}

std::string SysCatalogTable::tablet_id() const {
  return tablet_peer()->tablet_id();
}

Result<RelIdToAttributesMap> SysCatalogTable::ReadPgAttributeInfo(
    uint32_t database_oid, std::vector<uint32_t> table_oids) {
  TRACE_EVENT0("master", "ReadPgAttributeInfo");

  auto read_data =
      VERIFY_RESULT(TableReadData(database_oid, kPgAttributeTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto attrelid_col_id = VERIFY_RESULT(schema.ColumnIdByName("attrelid")).rep();
  const auto attname_col_id = VERIFY_RESULT(schema.ColumnIdByName("attname")).rep();
  const auto atttypid_col_id = VERIFY_RESULT(schema.ColumnIdByName("atttypid")).rep();
  const auto attstattarget_col_id = VERIFY_RESULT(schema.ColumnIdByName("attstattarget")).rep();
  const auto attlen_col_id = VERIFY_RESULT(schema.ColumnIdByName("attlen")).rep();
  const auto attnum_col_id = VERIFY_RESULT(schema.ColumnIdByName("attnum")).rep();
  const auto attndims_col_id = VERIFY_RESULT(schema.ColumnIdByName("attndims")).rep();
  const auto atttypmod_col_id = VERIFY_RESULT(schema.ColumnIdByName("atttypmod")).rep();
  const auto attbyval_col_id = VERIFY_RESULT(schema.ColumnIdByName("attbyval")).rep();
  const auto attstorage_col_id = VERIFY_RESULT(schema.ColumnIdByName("attstorage")).rep();
  const auto attalign_col_id = VERIFY_RESULT(schema.ColumnIdByName("attalign")).rep();
  const auto attnotnull_col_id = VERIFY_RESULT(schema.ColumnIdByName("attnotnull")).rep();
  const auto atthasdef_col_id = VERIFY_RESULT(schema.ColumnIdByName("atthasdef")).rep();
  const auto atthasmissing_col_id = VERIFY_RESULT(schema.ColumnIdByName("atthasmissing")).rep();
  const auto attidentity_col_id = VERIFY_RESULT(schema.ColumnIdByName("attidentity")).rep();
  const auto attisdropped_col_id = VERIFY_RESULT(schema.ColumnIdByName("attisdropped")).rep();
  const auto attislocal_col_id = VERIFY_RESULT(schema.ColumnIdByName("attislocal")).rep();
  const auto attinhcount_col_id = VERIFY_RESULT(schema.ColumnIdByName("attinhcount")).rep();
  const auto attcollation_col_id = VERIFY_RESULT(schema.ColumnIdByName("attcollation")).rep();

  dockv::ReaderProjection projection(schema);
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(attrelid_col_id);
    cond.set_op(QL_OP_IN);
    auto list_values = cond.add_operands()->mutable_value()->mutable_list_value();
    for (auto const table_oid : table_oids) {
      list_values->add_elems()->set_uint32_value(table_oid);
    }
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  RelIdToAttributesMap relid_attribute_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& attrelid_col = row.GetValue(attrelid_col_id);
    const auto& attname_col = row.GetValue(attname_col_id);
    const auto& atttypid_col = row.GetValue(atttypid_col_id);
    const auto& attstattarget_col = row.GetValue(attstattarget_col_id);
    const auto& attlen_col = row.GetValue(attlen_col_id);
    const auto& attnum_col = row.GetValue(attnum_col_id);
    const auto& attndims_col = row.GetValue(attndims_col_id);
    const auto& atttypmod_col = row.GetValue(atttypmod_col_id);
    const auto& attbyval_col = row.GetValue(attbyval_col_id);
    const auto& attstorage_col = row.GetValue(attstorage_col_id);
    const auto& attalign_col = row.GetValue(attalign_col_id);
    const auto& attnotnull_col = row.GetValue(attnotnull_col_id);
    const auto& atthasdef_col = row.GetValue(atthasdef_col_id);
    const auto& atthasmissing_col = row.GetValue(atthasmissing_col_id);
    const auto& attidentity_col = row.GetValue(attidentity_col_id);
    const auto& attisdropped_col = row.GetValue(attisdropped_col_id);
    const auto& attislocal_col = row.GetValue(attislocal_col_id);
    const auto& attinhcount_col = row.GetValue(attinhcount_col_id);
    const auto& attcollation_col = row.GetValue(attcollation_col_id);

    if (!attrelid_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read attrelid_col column from pg_attribute for database_oid: $0",
          database_oid);
    }

    uint32_t attrelid = attrelid_col->get().uint32_value();

    if (!attname_col || !atttypid_col || !attstattarget_col || !attlen_col || !attnum_col ||
        !attndims_col || !atttypmod_col || !attbyval_col || !attstorage_col ||
        !attalign_col || !attnotnull_col || !atthasdef_col || !atthasmissing_col ||
        !attidentity_col || !attisdropped_col || !attislocal_col || !attinhcount_col ||
        !attcollation_col) {
      return STATUS_FORMAT(
          Corruption,
          "Could not read some column(s) from pg_attribute for attrelid $0, databaseoid: $1",
          attrelid, database_oid);
    }

    int16_t attnum = attnum_col->get().int64_value();
    if (attnum < 0) {
      // Ignore system columns.
      VLOG(1) << "Ignoring system column (attnum = " << attnum_col->get().int16_value()
              << ") for attrelid: " << attrelid;
      continue;
    }

    string attname = attname_col->get().string_value();
    uint32_t atttypid = atttypid_col->get().uint32_value();
    if (atttypid == kPgInvalidOid) {
      // Ignore dropped columns.
      VLOG(1) << "Ignoring dropped column " << attname << " (atttypid = 0)"
              << " for attrelid: " << attrelid;
      continue;
    }

    PgAttributePB attribute;

    attribute.set_attrelid(attrelid);
    attribute.set_attnum(attnum);
    attribute.set_attname(attname);
    attribute.set_atttypid(atttypid);
    attribute.set_attstattarget(attstattarget_col->get().int32_value());
    attribute.set_attlen(attlen_col->get().int16_value());
    attribute.set_attndims(attndims_col->get().int32_value());
    // attcacheoff removed upstream PG; the proto field is kept required for cross-version
    // CDC/xCluster wire compat, so always emit -1. See PgAttributePB in master_replication.proto.
    attribute.set_attcacheoff(-1);
    attribute.set_atttypmod(atttypmod_col->get().int32_value());
    attribute.set_attbyval(attbyval_col->get().bool_value());
    attribute.set_attstorage(attstorage_col->get().int8_value());
    attribute.set_attalign(attalign_col->get().int8_value());
    attribute.set_attnotnull(attnotnull_col->get().bool_value());
    attribute.set_atthasdef(atthasdef_col->get().bool_value());
    attribute.set_atthasmissing(atthasmissing_col->get().bool_value());
    attribute.set_attidentity(attidentity_col->get().int8_value());
    attribute.set_attisdropped(attisdropped_col->get().bool_value());
    attribute.set_attislocal(attislocal_col->get().bool_value());
    attribute.set_attinhcount(attinhcount_col->get().int32_value());
    attribute.set_attcollation(attcollation_col->get().uint32_value());

    relid_attribute_map[attrelid].push_back(attribute);
  }
  return relid_attribute_map;
}

Result<RelTypeOIDMap> SysCatalogTable::ReadCompositeTypeFromPgClass(
    uint32_t database_oid, uint32_t type_oid) {
  TRACE_EVENT0("master", "ReadCompositeTypeFromPgClass");

  auto read_data = VERIFY_RESULT(TableReadData(database_oid, kPgClassTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName("oid")).rep();
  const auto reltype_col_id = VERIFY_RESULT(schema.ColumnIdByName("reltype")).rep();
  const auto relkind_col_id = VERIFY_RESULT(schema.ColumnIdByName("relkind")).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, reltype_col_id, relkind_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);
    RETURN_NOT_OK(iter->Init(spec));
  }

  RelTypeOIDMap reltype_oid_map;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& oid_col = row.GetValue(oid_col_id);
    const auto& reltype_col = row.GetValue(reltype_col_id);
    const auto& relkind_col = row.GetValue(relkind_col_id);

    if (!oid_col || !reltype_col || !relkind_col) {
      std::string corrupted_col;
      if (!oid_col) {
        corrupted_col = "oid";
      } else if (!reltype_col) {
        corrupted_col = "reltype";
      } else {
        corrupted_col = "relkind";
      }
      return STATUS_FORMAT(
          Corruption, "Could not read $0 column from pg_class for database_oid: $1", corrupted_col,
          database_oid);
    }
    uint32_t oid = oid_col->get().uint32_value();
    uint32_t reltype = reltype_col->get().uint32_value();
    int8_t relkind = relkind_col->get().int8_value();

    if (relkind != 'c') {
      continue;
    }

    if (type_oid != kPgInvalidOid && reltype != type_oid) {
      continue;
    }

    VLOG(1) << "Found composite tpye oid " << oid << " for reltype " << reltype << " in pg_class";
    reltype_oid_map[reltype] = oid;
  }
  return reltype_oid_map;
}

Result<tablet::TabletPtr> SysCatalogTable::Tablet() const {
  auto tablet_peer = this->tablet_peer();
  if (!tablet_peer) {
    return STATUS(ServiceUnavailable, "SysCatalog unavailable");
  }
  return tablet_peer->shared_tablet();
}

Result<PgTableReadData> SysCatalogTable::TableReadData(
    const TableId& original_table_id, const ReadHybridTime& read_ht) const {
  PgTableReadData result;
  const TableId table_id =
      VERIFY_RESULT(master_->ysql_manager().GetVersionSpecificCatalogTableId(original_table_id));
  result.table_id = table_id;
  result.tablet = VERIFY_RESULT(Tablet());
  result.table_info = VERIFY_RESULT(result.tablet->metadata()->GetTableInfo(table_id));
  result.read_hybrid_time = read_ht;
  return result;
}

Result<PgTableReadData> SysCatalogTable::TableReadData(
    uint32_t database_oid, uint32_t table_oid, const ReadHybridTime& read_ht) const {
  return TableReadData(GetPgsqlTableId(database_oid, table_oid), read_ht);
}

Status SysCatalogTable::ForceWrite(
    int8_t type, const std::string& item_id, const google::protobuf::Message& pb,
    QLWriteRequestPB::QLStmtType op_type, int64_t leader_term) {
  auto writer = NewWriter(leader_term);
  RETURN_NOT_OK(writer->Mutate(type, item_id, pb, op_type));
  return SyncWrite(writer.get());
}

Result<int64_t> SysCatalogTable::CountPgYbMigrationRows(
    uint32_t database_oid, const ReadHybridTime& read_time) {
  auto read_data = VERIFY_RESULT(
      TableReadData(database_oid, kPgYbMigrationTableOid, read_time));
  const auto& schema = read_data.schema();
  dockv::ReaderProjection projection(schema);
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /*condition=*/nullptr);
    RETURN_NOT_OK(iter->Init(spec));
  }
  qlexpr::QLTableRow row;
  int64_t count = 0;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    ++count;
  }
  return count;
}

Result<PgOid> SysCatalogTable::GetYsqlDatabaseOid(const NamespaceName& ns_name) {
  TRACE_EVENT0("master", __func__);
  auto read_data =
      VERIFY_RESULT(TableReadData(kTemplate1Oid, kPgDatabaseTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kOidColumnName)).rep();
  const auto datname_col_id =
      VERIFY_RESULT(schema.ColumnIdByName(kPgDatabaseDatNameColumnName)).rep();
  dockv::ReaderProjection projection(schema, {oid_col_id, datname_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    docdb::DocPgsqlScanSpec spec(schema, /* condition= */ nullptr);
    RETURN_NOT_OK(iter->Init(spec));
  }

  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto oid_col = row.GetValue(oid_col_id);
    const auto datname_col = row.GetValue(datname_col_id);
    if (!oid_col) {
      return STATUS(Corruption, "Could not read 'oid' column from pg_database");
    }
    if (!datname_col) {
      return STATUS(Corruption, "Could not read 'datname' column from pg_database");
    }
    if (datname_col->get().string_value() == ns_name) {
      return oid_col->get().uint32_value();
    }
  }
  return kPgInvalidOid;
}

// Fetch the oid and relfilenode from pg_class of yb_system database for the given relnamespace
// and table_name. This function services the request sent by PG backends (connected to dbs other
// than yb_system) to fetch info for tables in yb_system. There's no reason for these backends to
// use this API to fetch catalog table info as that remains the same across dbs. Hence, as an
// optimization, only consider oid > kPgFirstNormalObjectId when scanning pg_class.
Result<bool> SysCatalogTable::GetYsqlYbSystemTableInfo(
    PgOid relnamespace, const TableName& table_name, PgOid* oid, PgOid* relfilenode) {
  TRACE_EVENT0("master", __func__);
  auto db_oid = VERIFY_RESULT(GetYsqlDatabaseOid(kYbSystemDbName));

  auto read_data = VERIFY_RESULT(TableReadData(db_oid, kPgClassTableOid, ReadHybridTime()));
  const auto& schema = read_data.schema();

  const auto oid_col_id = VERIFY_RESULT(schema.ColumnIdByName(kOidColumnName)).rep();
  const auto relname_col_id = VERIFY_RESULT(schema.ColumnIdByName(kPgClassRelNameColumnName)).rep();
  const auto relnamespace_col_id =
      VERIFY_RESULT(schema.ColumnIdByName(kPgClassRelNamespaceColumnName)).rep();
  const auto relfilenode_col_id =
      VERIFY_RESULT(schema.ColumnIdByName(kPgClassRelFileNodeColumnName)).rep();

  dockv::ReaderProjection projection(
      schema, {oid_col_id, relname_col_id, relnamespace_col_id, relfilenode_col_id});

  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  auto request_scope = VERIFY_RESULT(VERIFY_RESULT(Tablet())->CreateRequestScope());
  {
    PgsqlConditionPB cond;
    cond.add_operands()->set_column_id(oid_col_id);
    cond.set_op(QL_OP_GREATER_THAN_EQUAL);
    cond.add_operands()->mutable_value()->set_uint32_value(kPgFirstNormalObjectId);
    docdb::DocPgsqlScanSpec spec(schema, &cond);
    RETURN_NOT_OK(iter->Init(spec));
  }

  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto oid_col = row.GetValue(oid_col_id);
    const auto relname_col = row.GetValue(relname_col_id);
    const auto relnamespace_col = row.GetValue(relnamespace_col_id);
    const auto relfilenode_col = row.GetValue(relfilenode_col_id);

    if (!oid_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read 'oid' column from pg_class in yb_system database");
    }
    if (!relname_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read 'relname' column from pg_class in yb_system database");
    }
    if (!relnamespace_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read 'relnamespace' column from pg_class in yb_system database");
    }
    if (!relfilenode_col) {
      return STATUS_FORMAT(
          Corruption, "Could not read 'relfilenode' column from pg_class in yb_system database");
    }
    if (relname_col->get().string_value() == table_name &&
        relnamespace_col->get().uint32_value() == relnamespace) {
      *oid = oid_col->get().uint32_value();
      *relfilenode = relfilenode_col->get().uint32_value();
      return true;
    }
  }

  LOG(INFO) << Format(
      "Could not find table '$0' in namespace $1 in yb_system database", table_name, relnamespace);

  return false;
}

const Schema& PgTableReadData::schema() const {
  return table_info->schema();
}

Result<ColumnId> PgTableReadData::ColumnByName(const std::string& name) const {
  return schema().ColumnIdByName(name);
}

Result<docdb::DocRowwiseIteratorPtr> PgTableReadData::NewUninitializedIterator(
    const dockv::ReaderProjection& projection) const {
  return tablet->NewUninitializedDocRowIterator(projection, read_hybrid_time, table_id);
}

Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>> PgTableReadData::NewIterator(
    const dockv::ReaderProjection& projection) const {
  return tablet->NewRowIterator(projection, read_hybrid_time, table_id);
}

} // namespace yb::master
