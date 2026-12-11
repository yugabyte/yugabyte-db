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
#pragma once

#include <functional>
#include <iosfwd>
#include <string>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/xcluster_types.h"

#include "yb/common/transaction.h"

#include "yb/client/client.h"
#include "yb/client/namespace_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/master/master_admin.pb.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/util/status_fwd.h"
#include "yb/util/monotime.h"
#include "yb/util/slice.h"
#include "yb/util/net/net_util.h"
#include "yb/util/net/sockaddr.h"
#include "yb/util/status.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/type_traits.h"
#include "yb/common/entity_ids.h"
#include "yb/consensus/consensus_types.pb.h"
#include "yb/common/snapshot.h"

#include "yb/encryption/encryption.pb.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_cluster.pb.h"
#include "yb/master/master_fwd.h"

#include "yb/tools/table_hash.h"
#include "yb/tools/xcluster_verify.h"
#include "yb/tools/yb-admin_cli.h"
#include "yb/rpc/rpc_fwd.h"

namespace yb {

class HybridTime;
class IsOperationDoneResult;

namespace consensus {
class ConsensusServiceProxy;
}

namespace client {
class YBClient;
class XClusterClient;
}

namespace tools {

// Whether a universe key rotation may use a key shorter than the universe's data keys.
YB_STRONGLY_TYPED_BOOL(AllowShortUniverseKey);

// Flags for list_snapshot command.
YB_DEFINE_ENUM(ListSnapshotsFlag, (SHOW_DETAILS)(NOT_SHOW_RESTORED)(SHOW_DELETED)(JSON));
using ListSnapshotsFlags = EnumBitSet<ListSnapshotsFlag>;

// Why ForEachLiveTabletServer did not visit a tablet server.
YB_DEFINE_ENUM(TabletServerSkipReason, (kMarkedDead)(kNoRpcAddress));

// Constants for disabling tablet splitting during PITR restores.
static constexpr double kPitrSplitDisableDurationSecs = 600;
static constexpr double kPitrSplitDisableCheckFreqMs = 500;

struct TypedNamespaceName {
  YQLDatabase db_type = YQL_DATABASE_UNKNOWN;
  std::string name;
};

class TableNameResolver {
 public:
  using Values = std::vector<client::YBTableName>;
  TableNameResolver(
      Values* values,
      std::vector<client::YBTableName>&& tables,
      std::vector<master::NamespaceIdentifierPB>&& namespaces);
  TableNameResolver(TableNameResolver&&);
  ~TableNameResolver();

  Result<bool> Feed(const std::string& value);
  const master::NamespaceIdentifierPB* last_namespace() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

HAS_MEMBER_FUNCTION(error);
HAS_MEMBER_FUNCTION(status);

template<class Response>
Status ResponseStatus(
    const Response& response,
    typename std::enable_if<HasMemberFunction_error<Response>::value, void*>::type = nullptr) {
  // Response has has_error method, use status from it.
  if (response.has_error()) {
    return StatusFromPB(response.error().status());
  }
  return Status::OK();
}

template<class Response>
Status ResponseStatus(
    const Response& response,
    typename std::enable_if<HasMemberFunction_status<Response>::value, void*>::type = nullptr) {
  if (response.has_status()) {
    return StatusFromPB(response.status());
  }
  return Status::OK();
}

class ImportSnapshotTableFilter;

class ClusterAdminClient {
 public:
  enum PeerMode {
    LEADER = 1,
    FOLLOWER
  };

  // Creates an admin client for host/port combination e.g.,
  // "localhost" or "127.0.0.1:7050" with the given timeout.
  ClusterAdminClient(std::string addrs, MonoDelta timeout);

  // Takes certificates from certs_dir instead of --certs_dir_name. Required when addrs names a
  // universe other than the one this tool was pointed at, since that universe may have its own
  // certificate authority.
  ClusterAdminClient(std::string addrs, MonoDelta timeout, std::string certs_dir);

  ClusterAdminClient(const HostPort& init_master_addr, MonoDelta timeout);

  virtual ~ClusterAdminClient();

  // Initialized the client and connects to the specified tablet server.
  Status Init();

  // Parse the user-specified change type to consensus change type
  Status ParseChangeType(
      const std::string& change_type,
      consensus::ChangeConfigType* cc_type);

  // Change the configuration of the specified tablet.
  Status ChangeConfig(
      const TabletId& tablet_id, const std::string& change_type, const PeerId& peer_uuid,
      const std::optional<std::string>& member_type);

  // Change the configuration of the master tablet.
  Status ChangeMasterConfig(
      const std::string& change_type, const std::string& peer_host, uint16_t peer_port,
      const std::string& peer_uuid = "");

  Status DumpMasterState(bool to_console);

  // List all the tables.
  Status ListTables(bool include_db_type,
                    bool include_table_id,
                    bool include_table_type);

  // List all tablets of this table
  Status ListTablets(const client::YBTableName& table_name,
                     int max_tablets,
                     bool json,
                     bool followers);

  // Tiered storage: where every replica of this table sits relative to its target tier, as the
  // master last heard from the tablet servers.
  Status GetTableTierInfo(const client::YBTableName& table_name);

  // Per Tablet list of all tablet servers
  Status ListPerTabletTabletServers(const PeerId& tablet_id);

  // Delete a single table by name.
  Status DeleteTable(const client::YBTableName& table_name);

  // Delete a single table by ID.
  Status DeleteTableById(const TableId& table_id);

  // Delete a single index by name.
  Status DeleteIndex(const client::YBTableName& table_name);

  // Delete a single index by ID.
  Status DeleteIndexById(const TableId& table_id);

  // Delete a single namespace by name.
  Status DeleteNamespace(const TypedNamespaceName& name);

  // Delete a single namespace by ID.
  Status DeleteNamespaceById(const NamespaceId& namespace_id);

  // Launch backfill for (deferred) indexes on the specified table.
  Status LaunchBackfillIndexForTable(const client::YBTableName& table_name);

  // Release object locks for specified transaction.
  Status ReleaseObjectLocksGlobal(const TransactionId& txn, uint32_t subtxn_id);

  // List all tablet servers known to master
  Status ListAllTabletServers(bool exclude_dead = false);

  Status RemoveTabletServer(const std::string& uuid);

  // List all masters
  Status ListAllMasters();

  // List the log locations of all tablet servers, by uuid
  Status ListTabletServersLogLocations();

  // Close open table readers and clear the RocksDB block cache on every tablet server in the
  // cluster.
  Status ClearRocksDBCache();

  // List all the tablets a certain tablet server is serving
  Status ListTabletsForTabletServer(const PeerId& ts_uuid);

  Status SetLoadBalancerEnabled(bool is_enabled);

  Status GetLoadBalancerState();

  Status GetLoadMoveCompletion();

  Status GetLeaderBlacklistCompletion();

  Status GetIsLoadBalancerIdle();

  Status ListLeaderCounts(const client::YBTableName& table_name);

  Result<std::unordered_map<std::string, int>> GetLeaderCounts(
      const client::YBTableName& table_name);

  Status SetupRedisTable();

  Status DropRedisTable();

  Status FlushTables(
      const std::vector<client::YBTableName>& table_names,
      MonoDelta timeout = MonoDelta::FromSeconds(30),
      bool add_indexes = false);

  Status FlushTablesById(
      const TableIds& table_id,
      MonoDelta timeout = MonoDelta::FromSeconds(30),
      bool add_indexes = false);

  Status CompactTables(
      const std::vector<client::YBTableName>& table_names,
      MonoDelta timeout = MonoDelta::FromSeconds(30),
      bool add_indexes = false,
      bool add_vector_indexes = false);

  Status CompactTablesById(
      const TableIds& table_id,
      MonoDelta timeout = MonoDelta::FromSeconds(30),
      bool add_indexes = false,
      bool add_vector_indexes = false);

  Status CompactionStatus(const client::YBTableName& table_name, bool show_tablets);

  Status FlushSysCatalog(bool all_peers = true);

  Status CompactSysCatalog(bool all_peers = true);

  Status ModifyTablePlacementInfo(const client::YBTableName& table_name,
                                  const std::string& placement_info,
                                  int replication_factor,
                                  const std::string& optional_uuid);

  Status ModifyPlacementInfo(std::string placement_infos,
                             int replication_factor,
                             const std::string& optional_uuid);

  Status ClearPlacementInfo();

  Status AddReadReplicaPlacementInfo(const std::string& placement_info,
                                     int replication_factor,
                                     const std::string& optional_uuid);

  Status ModifyReadReplicaPlacementInfo(const std::string& placement_uuid,
                                        const std::string& placement_info,
                                        int replication_factor);

  Status DeleteReadReplicaPlacementInfo();

  Status GetUniverseConfig();

  Status GetXClusterConfig();

  Status ChangeBlacklist(const std::vector<HostPort>& servers, bool add, bool blacklist_leader);

  Result<const master::NamespaceIdentifierPB&> GetNamespaceInfo(
      YQLDatabase db_type, const NamespaceName& namespace_name);

  Status LeaderStepDownWithNewLeader(
      const TabletId& tablet_id,
      const TabletServerId& dest_ts_uuid);

  Status MasterLeaderStepDown(
      const std::string& leader_uuid,
      const std::string& new_leader_uuid = std::string());

  Status SplitTablet(const TabletId& tablet_id, int split_factor);

  Status DisableTabletSplitting(int64_t disable_duration_ms, const std::string& feature_name);

  Status IsTabletSplittingComplete(bool wait_for_parent_deletion);

  Status CreateTransactionsStatusTable(const std::string& table_name);

  Status AddTransactionStatusTablet(const TableId& table_id);

  Result<TableNameResolver> BuildTableNameResolver(TableNameResolver::Values* tables);

  Result<std::string> GetMasterLeaderUuid();

  Status GetYsqlCatalogVersion(const TypedNamespaceName& ns);

  Result<rapidjson::Document> DdlLog();

  // Upgrade YSQL cluster (all databases) to the latest version, applying necessary migrations.
  // Note: Works with a tserver but is placed here (and not in yb-ts-cli) because it doesn't
  //       look like this workflow is a good fit there.
  Status UpgradeYsql(bool use_single_connection);

  Status StartYsqlMajorCatalogUpgrade();

  Result<IsOperationDoneResult> IsYsqlMajorCatalogUpgradeDone();

  Status WaitForYsqlMajorCatalogUpgrade();

  Status FinalizeYsqlMajorCatalogUpgrade();

  Status RollbackYsqlMajorCatalogVersion();

  Status GetYsqlMajorCatalogUpgradeState();

  Status FinalizeUpgrade(bool use_single_connection);

  // Set WAL retention time in secs for a table name.
  Status SetWalRetentionSecs(
    const client::YBTableName& table_name, const uint32_t wal_ret_secs);

  Status GetWalRetentionSecs(const client::YBTableName& table_name);

  Status GetAutoFlagsConfig();

  Status PromoteAutoFlags(const std::string& max_flag_class, const bool force);

  Status RollbackAutoFlags(uint32_t rollback_version);

  Status PromoteSingleAutoFlag(const std::string& process_name, const std::string& flag_name);
  Status DemoteSingleAutoFlag(const std::string& process_name, const std::string& flag_name);

  Status ListAllNamespaces(bool include_nonrunning = false);

  // Snapshot operations.
  Result<master::ListSnapshotsResponsePB> ListSnapshots(
      const ListSnapshotsFlags& flags, const TxnSnapshotId& snapshot_id = TxnSnapshotId::Nil(),
      bool prepare_for_backup = false, bool include_ddl_in_progress_tables = false);
  Status CreateSnapshot(
      const std::vector<client::YBTableName>& tables,
      std::optional<int32_t> retention_duration_hours,
      const bool add_indexes = true,
      const int flush_timeout_secs = 0);
  Status CreateNamespaceSnapshot(
      const TypedNamespaceName& ns, std::optional<int32_t> retention_duration_hours,
      bool add_indexes = true);
  Result<master::ListSnapshotRestorationsResponsePB> ListSnapshotRestorations(
      const TxnSnapshotRestorationId& restoration_id);
  Result<rapidjson::Document> CreateSnapshotSchedule(const client::YBTableName& keyspace,
                                                     MonoDelta interval, MonoDelta retention);
  Result<rapidjson::Document> ListSnapshotSchedules(const SnapshotScheduleId& schedule_id);
  Result<rapidjson::Document> DeleteSnapshotSchedule(const SnapshotScheduleId& schedule_id);
  Result<rapidjson::Document> RestoreSnapshotSchedule(
      const SnapshotScheduleId& schedule_id, HybridTime restore_at);
  Result<rapidjson::Document> CloneNamespace(
      const TypedNamespaceName& source_namespace, const std::string& target_namespace_name,
      HybridTime restore_at);
  Result<rapidjson::Document> ListClones(
      const NamespaceId& source_namespace_id, std::optional<uint32_t> seq_no);
  Status RestoreSnapshot(const std::string& snapshot_id, HybridTime timestamp);

  Result<rapidjson::Document> EditSnapshotSchedule(
      const SnapshotScheduleId& schedule_id,
      std::optional<MonoDelta> new_interval,
      std::optional<MonoDelta> new_retention);

  Status DeleteSnapshot(const std::string& snapshot_id);
  Status AbortSnapshotRestore(const TxnSnapshotRestorationId& restoration_id);
  Status CreateSnapshotMetaFile(const std::string& snapshot_id, const std::string& file_name);

  Status ImportSnapshotMetaFile(
      const std::string& file_name, const TypedNamespaceName& keyspace,
      const std::vector<client::YBTableName>& tables, bool selective_import);
  Status ListReplicaTypeCounts(const client::YBTableName& table_name);

  Status SetPreferredZones(const std::vector<std::string>& preferred_zones);

  Status RotateUniverseKey(const std::string& key_path, AllowShortUniverseKey allow_short_key);

  Status DisableEncryption();

  Status IsEncryptionEnabled();

  Status AddUniverseKeyToAllMasters(
      const std::string& key_id, const std::string& universe_key);

  Status AllMastersHaveUniverseKeyInMemory(const std::string& key_id);

  Status RotateUniverseKeyInMemory(
      const std::string& key_id, AllowShortUniverseKey allow_short_key);

  Status SetEncryptionAlgorithm(encryption::EncryptionAlgorithmPB algorithm);

  Status DisableEncryptionInMemory();

  Status WriteUniverseKeyToFile(const std::string& key_id, const std::string& file_name);

  Status AreNodesSafeToTakeDown(
      const std::vector<std::string>& tserver_uuids, const std::vector<std::string>& master_uuids,
      int follower_lag_bound_ms);

  Status CreateCDCSDKDBStream(
      const TypedNamespaceName& ns, const std::string& CheckPointType,
      const cdc::CDCRecordType RecordType,
      const std::string& ConsistentSnapshotOption,
      const bool& is_dynamic_tables_enabled,
      const std::unordered_set<std::string>& bound_table_ids = {});

  Status DeleteCDCStream(const std::string& stream_id, bool force_delete = false);

  Status DeleteCDCSDKDBStream(const std::string& db_stream_id);

  Status ListCDCStreams(const TableId& table_id);

  Status ListCDCSDKStreams(const std::string& namespace_name);

  Status GetCDCDBStreamInfo(const std::string& db_stream_id);

  Status PrepareReplicationSlotsForTransactionalDDL(const std::string& slot_name);

  Status InvalidateCDCStreamMetadataCaches();

  Status DisableDynamicTableAdditionOnCDCSDKStream(const std::string& stream_id);

  Status SetReplicationSlotCatalogBarrier(const std::string& slot_name);

  Status PauseReplicationSlot(const std::string& slot_name, MonoDelta timeout);

  Status ReleaseReplicationSlot(const std::string& slot_name);

  Status RemoveUserTableFromCDCSDKStream(const std::string& stream_id, const std::string& table_id);

  Status ValidateAndSyncCDCStateEntriesForCDCSDKStream(const std::string& stream_id);

  Status CleanupStaleCDCStreams(bool dry_run);

  Status SetupNamespaceReplicationWithBootstrap(const std::string& replication_id,
                                  const std::vector<std::string>& producer_addresses,
                                  const TypedNamespaceName& ns,
                                  bool transactional);

  Status SetupUniverseReplication(const std::string& replication_group_id,
                                  const std::vector<std::string>& producer_addresses,
                                  const std::vector<TableId>& tables,
                                  const std::vector<std::string>& producer_bootstrap_ids,
                                  bool transactional);

  Status DeleteUniverseReplication(const std::string& replication_group_id,
                                   bool ignore_errors = false);

  Status AlterUniverseReplication(
      const std::string& replication_group_id, const std::vector<std::string>& producer_addresses,
      const std::vector<TableId>& add_tables, const std::vector<TableId>& remove_tables,
      const std::vector<std::string>& producer_bootstrap_ids_to_add,
      const NamespaceId& source_namespace_to_remove, bool remove_table_ignore_errors = false);

  Status RenameUniverseReplication(const std::string& old_universe_name,
                                   const std::string& new_universe_name);

  Status WaitForReplicationBootstrapToFinish(const std::string& replication_id);

  Status WaitForSetupUniverseReplicationToFinish(const std::string& replication_group_id);

  Status SetUniverseReplicationEnabled(const std::string& replication_group_id,
                                       bool is_enabled);

  Status PauseResumeXClusterProducerStreams(
      const std::vector<std::string>& stream_ids, bool is_paused);

  Status BootstrapProducer(const std::vector<TableId>& table_id);

  Status WaitForReplicationDrain(
      const std::vector<xrepl::StreamId>& stream_ids, const std::string& target_time);

  Status GetReplicationInfo(const std::string& replication_group_id);

  Result<rapidjson::Document> GetXClusterSafeTime(bool include_lag_and_skew = false);

  Result<rapidjson::Document> GetPersistenceBlockMap();

  Status XClusterFailover(const std::string& replication_group_id);

  Status WaitForXClusterFailoverToFinish(const std::string& replication_group_id);

  Result<bool> IsXClusterBootstrapRequired(
      const xcluster::ReplicationGroupId& replication_group_id, const NamespaceId namespace_id);

  Status WaitForCreateXClusterReplication(
      const xcluster::ReplicationGroupId& replication_group_id,
      const std::string& target_master_addresses);

  Status WaitForAlterXClusterReplication(
      const xcluster::ReplicationGroupId& replication_group_id,
      const std::string& target_master_addresses);

  client::XClusterClient XClusterClient();

  Status RepairOutboundXClusterReplicationGroupAddTable(
      const xcluster::ReplicationGroupId& replication_group_id, const TableId& table_id,
      const xrepl::StreamId& stream_id);

  Status RepairOutboundXClusterReplicationGroupRemoveTable(
      const xcluster::ReplicationGroupId& replication_group_id, const TableId& table_id);

  using NamespaceMap = std::unordered_map<NamespaceId, client::NamespaceInfo>;
  Result<const NamespaceMap&> GetNamespaceMap(bool include_nonrunning = false);

  Result<master::DumpSysCatalogEntriesResponsePB> DumpSysCatalogEntries(
      master::SysRowEntryType entry_type, const std::string& entity_id_filter);

  Status DumpSysCatalogEntriesAction(
      master::SysRowEntryType entry_type, const std::string& folder_path,
      const std::string& entry_id_filter);

  Status WriteSysCatalogEntry(
      master::WriteSysCatalogEntryRequestPB::WriteOp operation, master::SysRowEntryType entry_type,
      const std::string& entity_id, const std::string& pb_debug_string);

  Status WriteSysCatalogEntryAction(
      master::WriteSysCatalogEntryRequestPB::WriteOp operation, master::SysRowEntryType entry_type,
      const std::string& entry_id, const std::string& file_path, bool force);

  // List the uuids of all masters/tservers known to the master leader.
  Result<std::unordered_set<std::string>> ListAllKnownMasterUuids();
  Result<std::unordered_set<std::string>> ListAllKnownTabletServersUuids();

  // get_table_hash: hash the table and print the per-tablet breakdown plus the totals, including
  // the continuation key if max_rows stopped the scan early.
  Status GetTableXorHash(
      const TableId& table_id, uint64_t read_ht, Slice start_key = Slice(),
      Slice end_key = Slice(), uint64_t max_rows = 0);

  // Hash one table at read_ht without printing. verbose, if set, gets the human-readable
  // per-tablet dump that get_table_hash prints. max_rows > 0 caps the scan for every partitioning
  // scheme; next_key is set when the cap stops the scan before end_key.
  Result<TableHashTotals> ComputeTableXorHash(
      const TableId& table_id, uint64_t read_ht, Slice start_key = Slice(),
      Slice end_key = Slice(), std::ostream* verbose = nullptr, uint64_t max_rows = 0);

  // Fingerprint of the table's current catalog schema. This only talks to the master, so verify can
  // afford to call it both before and after hashing a slice.
  Result<SchemaFingerprint> GetSchemaFingerprint(const TableId& table_id);

  // Vector index contents are not part of DumpTabletData's row hash.
  Result<bool> IsVectorIndex(const TableId& table_id);

  // The xCluster safe time of the namespace this table belongs to, on the cluster this client is
  // connected to. Only meaningful on a target: safe time is the minimum, over every producer
  // tablet replicating into that namespace, of what has been applied here, so it covers every
  // replicated table in the namespace including table_id. Fails when the namespace has no safe
  // time (no transactional inbound replication, or it has not been computed yet).
  Result<uint64_t> GetXClusterSafeTimeForTable(const TableId& table_id);

  // Schema-sandwich one slice against source, using this client as the target. Runs the algorithm
  // in VerifyXClusterSlice with the two clients supplying the schema and hash calls, and returns
  // the outcome rather than printing it.
  Result<SliceVerifyOutcome> VerifyXClusterSliceAgainst(
      ClusterAdminClient* source, const SliceVerifyRequest& req);

  // Discovers a replication group's source and table pairs from this target, then verifies every
  // pair. Slice outcomes and the final summary are printed as JSON records.
  //
  // source_certs_dir names the certificates for reaching the source universe; empty falls back to
  // the certificate flags, which is only correct when both universes share a certificate authority.
  Status VerifyXClusterGroup(
      const xcluster::ReplicationGroupId& replication_group_id,
      const GroupVerifyOptions& options,
      const std::unordered_set<TableId>& skip_source_table_ids,
      const std::string& source_certs_dir);

  // Every user table and index in the namespace that owns `table_id`, for expanding a colocation
  // parent into the tables worth verifying: the parent holds no user rows, only a dummy
  // `parent_column` schema.
  //
  // This is the whole namespace, not just the tables sharing the parent's tablet. The two coincide
  // for a colocated database under db-scoped replication, where every table is replicated, but not
  // for a tablegroup parent, so a caller needing the parent's tablet mates must narrow this itself.
  //
  // Non-vector indexes are included: a colocated index lives in the parent's tablet, so
  // IsTableEligibleForXClusterReplication rejects it as a secondary table and it never gets its own
  // stream -- the parent's carries it. Leaving it out would mean the one kind of index the group
  // cannot name is also the one kind nothing verifies. A non-colocated index arrives as an ordinary
  // pair and is deduped against what this returns. Vector indexes are paired during discovery and
  // then skipped because DumpTabletData deliberately does not hash their data.
  Result<std::vector<client::YBTableName>> ListUserTablesInNamespaceOf(const TableId& table_id);

  // The table's tablet boundaries, as the key ranges a sweep can verify it in concurrently. These
  // are logical key intervals rather than anything about placement, so they remain meaningful
  // against a target cluster split into different tablets.
  Result<std::vector<KeyRange>> ListTableKeyRanges(const TableId& table_id);

 protected:
  // Fetch the locations of the replicas for a given tablet from the Master.
  Status GetTabletLocations(const TabletId& tablet_id,
                            master::TabletLocationsPB* locations);

  // Fetch information about the location of a tablet peer from the leader master.
  Status GetTabletPeer(
      const TabletId& tablet_id,
      PeerMode mode,
      master::TSInfoPB* ts_info);

  // Set the uuid and the socket information for a peer of this tablet.
  Status SetTabletPeerInfo(
      const TabletId& tablet_id,
      PeerMode mode,
      PeerId* peer_uuid,
      HostPort* peer_addr);

  // Fetch the latest list of tablet servers from the Master.
  Status ListTabletServers(
      google::protobuf::RepeatedPtrField<master::ListTabletServersResponsePB_Entry>* servers);

  // Look up the RPC address of the server with the specified UUID from the Master.
  Result<HostPort> GetFirstRpcAddressForTS(const std::string& uuid);

  // Look up the registration of the server with the specified UUID from the Master.
  Result<ServerRegistrationPB> GetTSRegistration(const std::string& uuid);

  // Step down the leader of this tablet.
  // If leader_uuid is empty, look it up with the master.
  // If leader_uuid is not empty, must provide a leader_proxy.
  // If new_leader_uuid is not empty, it is used as a suggestion for the StepDown operation.
  Status LeaderStepDown(
      const PeerId& leader_uuid,
      const TabletId& tablet_id,
      const PeerId& new_leader_uuid,
      std::unique_ptr<consensus::ConsensusServiceProxy>* leader_proxy);

  Status StartElection(const std::string& tablet_id);

  Status WaitUntilMasterLeaderReady();

  template <class Resp, class F>
  Status RequestMasterLeader(Resp* resp, const F& f, const MonoDelta& timeout = MonoDelta::kZero) {
    const MonoDelta local_timeout = (timeout == MonoDelta::kZero ? timeout_ : timeout);

    auto deadline = CoarseMonoClock::now() + local_timeout;
    rpc::RpcController rpc;
    rpc.set_timeout(local_timeout);
    for (;;) {
      resp->Clear();
      RETURN_NOT_OK(f(&rpc));

      auto status = ResponseStatus(*resp);
      if (status.ok()) {
        return Status::OK();
      }

      if (!status.IsLeaderHasNoLease() && !status.IsLeaderNotReadyToServe() &&
          !status.IsServiceUnavailable()) {
        return status;
      }

      auto timeout = deadline - CoarseMonoClock::now();
      if (timeout <= MonoDelta::kZero) {
        return status;
      }

      rpc.Reset();
      rpc.set_timeout(timeout);
      ResetMasterProxy();
    }
  }

  void ResetMasterProxy(const HostPort& leader_addr = HostPort());

  std::string master_addr_list_;
  HostPort init_master_addr_;
  const MonoDelta timeout_;
  // Empty means the --certs_dir_name and --certs_dir flags decide.
  const std::string certs_dir_;
  HostPort leader_addr_;
  std::unique_ptr<rpc::SecureContext> secure_context_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
  std::unique_ptr<master::MasterAdminProxy> master_admin_proxy_;
  std::unique_ptr<master::MasterBackupProxy> master_backup_proxy_;
  std::unique_ptr<master::MasterClientProxy> master_client_proxy_;
  std::unique_ptr<master::MasterClusterProxy> master_cluster_proxy_;
  std::unique_ptr<master::MasterDdlProxy> master_ddl_proxy_;
  std::unique_ptr<master::MasterEncryptionProxy> master_encryption_proxy_;
  std::unique_ptr<master::MasterReplicationProxy> master_replication_proxy_;
  std::unique_ptr<master::MasterTestProxy> master_test_proxy_;

  // Skip yb_client_ and related fields' initialization.
  std::unique_ptr<client::YBClient> yb_client_;
  bool initted_ = false;

 private:
  Result<master::ListMastersResponsePB> GetAllMasters();

  Status DiscoverAllMasters(
    const HostPort& init_master_addr, std::string* all_master_addrs);

  // If init_master_addr_.host() is empty, uses the first entry from master_addr_list_
  // and rediscovers all masters; otherwise returns master_addr_list_ parsed as HostPorts.
  Result<std::vector<HostPort>> HostPortsOfAllMasters();

  // Invokes the given action on each master from HostPortsOfAllMasters(). On first failure
  // logs and returns that status; on success logs each host. op_name is used in log messages.
  Status InvokeRpcOnAllMasters(
      const std::function<Status(const HostPort&)>& action,
      const std::string& op_name);

  // Parses a placement info string of the form
  // "cloud1.region1.zone1[:min_num_replicas[:max_num_replicas]],..."
  // and puts the result in placement_info_pb. If no RF is specified for a placement block, a
  // default of 1 is used. This function does not validate correctness; that is done in
  // CatalogManagerUtil::IsPlacementInfoValid.
  Status FillPlacementInfo(
      PlacementInfoPB* placement_info_pb, const std::string& placement_str);

  Result<int> GetReadReplicaConfigFromPlacementUuid(
      ReplicationInfoPB* replication_info, const std::string& placement_uuid);

  Result<master::GetMasterClusterConfigResponsePB> GetMasterClusterConfig();

  Result<master::GetMasterXClusterConfigResponsePB> GetMasterXClusterConfig();

  // Perform RPC call without checking Response structure for error
  template<class Response, class Request, class Object>
  Result<Response> InvokeRpcNoResponseCheck(
      Status (Object::*func)(const Request&, Response*, rpc::RpcController*) const,
      const Object& obj, const Request& req, const char* error_message = nullptr,
      const MonoDelta timeout = MonoDelta());

  // Perform RPC call by calling InvokeRpcNoResponseCheck
  // and check Response structure for error by using its has_error method (if any)
  template<class Response, class Request, class Object>
  Result<Response> InvokeRpc(
      Status (Object::*func)(const Request&, Response*, rpc::RpcController*) const,
      const Object& obj, const Request& req, const char* error_message = nullptr,
      const MonoDelta timeout = MonoDelta());

  Result<TxnSnapshotId> SuitableSnapshotId(
      const SnapshotScheduleId& schedule_id, HybridTime restore_at, CoarseTimePoint deadline);

  Status SendEncryptionRequest(
      const std::string& key_path, bool enable_encryption, AllowShortUniverseKey allow_short_key);

  Result<HostPort> GetFirstRpcAddressForTS();

  // Calls visit for every tablet server the master lists, alive ones first. Tablet servers the
  // master marks DEAD or that have no RPC address are not visited; on_skip gets the entry and the
  // reason instead, so one unreachable node does not abort the rest of the cluster. Failures inside
  // visit are the caller's to report, and the loop continues past them. Fails only if the master
  // cannot list the tablet servers.
  Status ForEachLiveTabletServer(
      const std::function<void(
          const master::ListTabletServersResponsePB_Entry& server, const HostPort& ts_addr)>& visit,
      const std::function<void(
          const master::ListTabletServersResponsePB_Entry& server,
          TabletServerSkipReason reason)>& on_skip);

  void CleanupEnvironmentOnSetupUniverseReplicationFailure(
    const std::string& replication_group_id, const Status& failure_status);

  Status DisableTabletSplitsDuringRestore(CoarseTimePoint deadline);

  Result<rapidjson::Document> RestoreSnapshotScheduleDeprecated(
      const SnapshotScheduleId& schedule_id, HybridTime restore_at);

  std::string GetDBTypeName(const master::SysNamespaceEntryPB& pb);
  // Map: Old name -> New name.
  typedef std::unordered_map<NamespaceName, NamespaceName> NSNameToNameMap;
  Status UpdateUDTypes(
      QLTypePB* pb_type, bool* update_meta, const NSNameToNameMap& ns_name_to_name);

  Status ProcessSnapshotInfoPBFile(const std::string& file_name, const TypedNamespaceName& keyspace,
      ImportSnapshotTableFilter *table_filter);

  NamespaceMap namespace_map_;

  DISALLOW_COPY_AND_ASSIGN(ClusterAdminClient);
};

static constexpr const char* kColumnSep = " \t";

std::string RightPadToUuidWidth(const std::string &s);

Result<TypedNamespaceName> ParseNamespaceName(
    const std::string& full_namespace_name,
    const YQLDatabase default_if_no_prefix = YQL_DATABASE_CQL);

void AddStringField(
    const char* name, const std::string& value, rapidjson::Value* out,
    rapidjson::Value::AllocatorType* allocator);

// Renders hybrid time to string for user, time is rendered in local TZ.
std::string HybridTimeToString(HybridTime ht);

}  // namespace tools
}  // namespace yb
