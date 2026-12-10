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

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <gtest/gtest_prod.h>

#include "yb/client/client_fwd.h"

#include "yb/common/constants.h"
#include "yb/common/snapshot.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/docdb/local_waiting_txn_registry.h"

#include "yb/gutil/callback.h"
#include "yb/gutil/macros.h"
#include "yb/gutil/ref_counted.h"
#include "yb/gutil/stl_util.h"

#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/options.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/metadata.pb.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/tablet_splitter.h"

#include "yb/tserver/tserver_fwd.h"
#include "yb/tserver/tserver_admin.fwd.h"
#include "yb/tserver/tablet_memory_manager.h"
#include "yb/tserver/tablet_peer_lookup.h"
#include "yb/tserver/ts_data_size_metrics.h"
#include "yb/tserver/tserver_types.pb.h"

#include "yb/util/status_fwd.h"
#include "yb/util/locks.h"
#include "yb/util/lru_cache.h"
#include "yb/util/rw_mutex.h"
#include "yb/util/shared_lock.h"
#include "yb/util/threadpool.h"

namespace yb {

class GarbageCollector;
class FsManager;
class HostPort;
class Schema;
class BackgroundTask;
class XClusterSafeTimeTest;

namespace consensus {
class RaftConfigPB;
} // namespace consensus

namespace tserver {
class TabletServer;
class FullCompactionManager;
class TierMigrationReconciler;

using rocksdb::MemoryMonitor;

// Map of tablet id -> transition reason string.
typedef std::unordered_map<TabletId, std::string> TransitionInProgressMap;

class TransitionInProgressDeleter;
struct TabletCreationMetadata;
typedef std::vector<TabletCreationMetadata> SplitTabletsCreationMetadata;

typedef Callback<void(tablet::TabletPeerPtr)> ConsensusChangeCallback;

class TabletFlusher;
class TabletMetadataValidator;

// If 'expr' fails, log a message, tombstone the given tablet, and return the
// error status.
#define TOMBSTONE_NOT_OK(expr, meta, uuid, msg, ts_manager_ptr) \
  do { \
    Status _s = (expr); \
    if (PREDICT_FALSE(!_s.ok())) { \
      tserver::LogAndTombstone((meta), (msg), (uuid), _s, ts_manager_ptr); \
      return _s; \
    } \
  } while (0)

// Type of tablet directory.
YB_DEFINE_ENUM(TabletDirType, (kData)(kWal));
YB_DEFINE_ENUM(TabletRemoteSessionType, (kBootstrap)(kSnapshotTransfer));

YB_STRONGLY_TYPED_BOOL(MarkDirtyAfterRegister);
YB_STRONGLY_TYPED_BOOL(ShouldWait);

struct AdminCompactionOptions {
  ShouldWait should_wait;
  rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe;
  TableIdsPtr vector_index_ids;
  tablet::VectorIndexOnly vector_index_only;
  // Until when to wait for a tablet that is completing startup to enable compactions. The default
  // does not wait.
  CoarseTimePoint deadline = CoarseTimePoint();

  AdminCompactionOptions() = delete;

  AdminCompactionOptions(
      ShouldWait should_wait_,
      rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe_ =
          rocksdb::SkipCorruptDataBlocksUnsafe::kFalse,
      TableIdsPtr vector_index_ids_ = {},
      tablet::VectorIndexOnly vector_index_only_ = tablet::VectorIndexOnly::kTrue)
      : should_wait(should_wait_),
        skip_corrupt_data_blocks_unsafe(skip_corrupt_data_blocks_unsafe_),
        vector_index_ids(std::move(vector_index_ids_)),
        vector_index_only(vector_index_only_) {}
};

// Keeps track of the tablets hosted on the tablet server side.
//
// TODO: will also be responsible for keeping the local metadata about
// which tablets are hosted on this server persistent on disk, as well
// as re-opening all the tablets at startup, etc.
class TSTabletManager : public tserver::TabletPeerLookupIf, public tablet::TabletSplitter {
 public:
  typedef std::vector<std::shared_ptr<tablet::TabletPeer>> TabletPeers;
  typedef std::vector<tablet::TabletPtr> TabletPtrs;

  // Construct the tablet manager.
  // 'fs_manager' must remain valid until this object is destructed.
  TSTabletManager(FsManager* fs_manager,
                  TabletServer* server,
                  MetricRegistry* metric_registry);

  virtual ~TSTabletManager();

  // Load all tablet metadata blocks from disk, and open their respective tablets.
  // Upon return of this method all existing tablets are registered, but
  // the bootstrap is performed asynchronously.
  Status Init();
  Status Start();

  void StartScheduledTask(rpc::Poller* task, const std::string& name, MonoDelta interval);

  Status RegisterServiceCallback(
      StatefulServiceKind service_kind, ConsensusChangeCallback callback);

  // Waits for all the bootstraps to complete.
  // Returns Status::OK if all tablets bootstrapped successfully. If
  // the bootstrap of any tablet failed returns the failure reason for
  // the first tablet whose bootstrap failed.
  Status WaitForAllBootstrapsToFinish(MonoDelta timeout = MonoDelta());

  // Starts shutdown process.
  void StartShutdown();
  // Completes shutdown process and waits for it's completeness.
  void CompleteShutdown();

  rpc::ThreadPoolTag PoolTagForTablet(const tablet::TabletPtr& tablet);

  ThreadPool* tablet_prepare_pool() const { return tablet_prepare_pool_.get(); }
  ThreadPool* raft_pool() const { return raft_pool_.get(); }
  ThreadPool* snapshot_cleanup_pool() const { return snapshot_cleanup_pool_.get(); }
  TabletFlusher& tablet_flusher() const { return *tablet_flusher_; }
  rpc::ThreadPool* raft_notifications_pool() const {
    return raft_notifications_pool_.get();
  }
  ThreadPool* read_pool() const { return read_pool_.get(); }
  ThreadPool* append_pool() const { return append_pool_.get(); }
  ThreadPool* log_sync_pool() const { return log_sync_pool_.get(); }
  ThreadPool* full_compaction_pool() const { return full_compaction_pool_.get(); }
  ThreadPool* admin_triggered_compaction_pool() const {
    return admin_triggered_compaction_pool_.get();
  }
  ThreadPool* waiting_txn_pool() const { return waiting_txn_pool_.get(); }
  ThreadPool* flush_bootstrap_state_pool() const { return flush_bootstrap_state_pool_.get(); }

  // Create a new tablet and register it with the tablet manager. The new tablet
  // is persisted on disk and opened before this method returns.
  //
  // If tablet_peer is non-NULL, the newly created tablet will be returned.
  //
  // If another tablet already exists with this ID, logs a DFATAL
  // and returns a bad Status.

  // Tiered storage
  // 'target_storage_tier', when non-empty, is a tiered-storage tier label (e.g. "ssd", "hdd")
  // that this tablet's home directory (path_id 0) should be placed on. Derived
  // from the storage_tier of the tablespace the tablet's table belongs to. If the requested
  // tier has no disks configured on this node, we fall back to the node's default disk
  // selection policy rather than failing tablet creation.
  Result<tablet::TabletPeerPtr> CreateNewTablet(
      const tablet::TableInfoPtr& table_info,
      const std::string& tablet_id,
      const dockv::Partition& partition,
      consensus::RaftConfigPB config,
      const bool colocated = false,
      const std::vector<SnapshotScheduleId>& snapshot_schedules = {},
      const std::unordered_set<StatefulServiceKind>& hosted_services = {},
      const std::string& target_storage_tier = std::string());

  Status ApplyTabletSplit(
      tablet::SplitOperation* operation, log::Log* raft_log,
      std::optional<consensus::RaftConfigPB> committed_raft_config) override;

  Status ApplyCloneTablet(
      tablet::CloneOperation* operation, log::Log* raft_log,
      std::optional<consensus::RaftConfigPB> committed_raft_config) override;

  // Delete the specified tablet.
  // 'delete_type' must be one of TABLET_DATA_DELETED or TABLET_DATA_TOMBSTONED
  // or else returns Status::IllegalArgument.
  // 'cas_config_opid_index_less_or_equal' is optionally specified to enable an
  // atomic DeleteTablet operation that only occurs if the latest committed
  // raft config change op has an opid_index equal to or less than the specified
  // value. If not, 'error_code' is set to CAS_FAILED and a non-OK Status is
  // returned.
  // If `hide_only` is true, then just hide tablet instead of deleting it.
  // If `keep_data` is true, then on disk data is not deleted.
  // If `resp` is non-null, it is populated with metadata about the deleted
  // tablet (directories involved in the delete)
  Status DeleteTablet(
      const TabletId& tablet_id, tablet::TabletDataState delete_type,
      tablet::ShouldAbortActiveTransactions should_abort_active_txns,
      const std::optional<int64_t>& cas_config_opid_index_less_or_equal, bool hide_only,
      bool keep_data, std::optional<TabletServerErrorPB::Code>* error_code,
      std::optional<TransactionId>&& exclude_aborting_txn_id = std::nullopt,
      DeleteTabletResponsePB* resp = nullptr);

  // Lookup the given tablet peer by its ID. Returns nullptr if the tablet peer is not found.
  //
  // WARNING: Just because a tablet peer is found does not mean that the associated tablet has not
  //          already been deleted. Be prepared for the associated tablet (e.g., from
  //          TabletPeer::shared_tablet()) to not exist. The common scenario when this happens is
  //          when a tablet replica has been moved off of a node after that node (re-)started.
  tablet::TabletPeerPtr LookupTablet(const TabletId& tablet_id) const;
  tablet::TabletPeerPtr LookupTablet(const Slice& tablet_id) const;

  // Lookup the given tablet peer by its ID.
  // Returns NotFound error if the tablet is not found.
  Result<tablet::TabletPeerPtr> GetTablet(const TabletId& tablet_id) const;
  Result<tablet::TabletPeerPtr> GetTablet(const Slice& tablet_id) const;

  Result<tablet::TabletPeerPtr> GetTablet(const char* tablet_id) const {
    return GetTablet(Slice(tablet_id));
  }

  Result<consensus::RetryableRequests> GetTabletRetryableRequests(
      const TabletId& tablet_id) const;

  // Lookup the given tablet peer by its ID.
  // Returns NotFound error if the tablet is not found.
  // Returns IllegalState if the tablet cannot serve requests.
  Result<tablet::TabletPeerPtr> GetServingTablet(const TabletId& tablet_id) const override;
  Result<tablet::TabletPeerPtr> GetServingTablet(const Slice& tablet_id) const override;

  const NodeInstancePB& NodeInstance() const override;

  Status GetRegistration(ServerRegistrationPB* reg) const override;

  // Initiate remote bootstrap of the specified tablet.
  // See the StartRemoteBootstrap() RPC declaration in consensus.proto for details.
  // Currently this runs the entire procedure synchronously.
  // TODO: KUDU-921: Run this procedure on a background thread.
  virtual Status
      StartRemoteBootstrap(const consensus::StartRemoteBootstrapRequestPB& req) override;

  // Initiate remote snapshot transfer of the specified tablet.
  Status StartRemoteSnapshotTransfer(const StartRemoteSnapshotTransferRequestPB& req);

  // Generate a tablet report.
  //
  // This will report any tablets which have changed since the last acknowleged
  // tablet report. Once the report is successfully transferred, call
  // MarkTabletReportAcknowledged() to clear the incremental state. Otherwise, the
  // next tablet report will continue to include the same tablets until one
  // is acknowleged.
  // 'include_bootstrap' flag indicates whether to include bootstrapped tablets that have not
  // changed.  Normal reports include bootstrap information on every HB, but full reports do not.
  //
  // This is thread-safe to call along with tablet modification, but not safe
  // to call from multiple threads at the same time.
  void GenerateTabletReport(master::TabletReportPB* report, bool include_bootstrap = true);

  // Start a full tablet report and reset any incremental state tracking.
  void StartFullTabletReport(master::TabletReportPB* report);

  // Mark that the master successfully received and processed the given tablet report.
  // 'seq_num' - only remove tablets unchanged since the acknowledged report sequence number.
  // 'updates' - explicitly ACK'd updates from the Master, may be a subset of request tablets.
  // 'dirty_check' - DEBUG. Confirm we've processed all dirty tablets after a full sweep.
  void MarkTabletReportAcknowledged(uint32_t seq_num,
                                    const master::TabletReportUpdatesPB& updates,
                                    bool dirty_check = false);

  // Adjust the max number of tablets that will be included in a single report.
  // This is normally controlled by a master-configured GFLAG.
  void SetReportLimit(int32_t limit) {
    std::lock_guard write_lock(mutex_);
    report_limit_ = limit;
  }
  int32_t GetReportLimit() {
    SharedLock<RWMutex> read_lock(mutex_);
    return report_limit_;
  }

  // Get all of the tablets currently hosted on this server.
  TabletPeers GetTabletPeers(
      TabletPtrs* tablet_ptrs = nullptr,
      UserTabletsOnly user_tablets_only = UserTabletsOnly::kFalse) const;
  // Get all of the tablets currently hosted on this server that belong to a given table.
  TabletPeers GetTabletPeersWithTableId(const TableId& table_id) const;
  void GetTabletPeersUnlocked(
      TabletPeers* tablet_peers,
      UserTabletsOnly user_tablets_only =
          UserTabletsOnly::kFalse) const REQUIRES_SHARED(mutex_);
  void PreserveLocalLeadersOnly(std::vector<const TabletId*>* tablet_ids) const;

  // Get TabletPeers for all status tablets hosted on this server.
  TabletPeers GetStatusTabletPeers();

  // Callback used for state changes outside of the control of TsTabletManager, such as a consensus
  // role change. They are applied asynchronously internally.
  void ApplyChange(const TabletId& tablet_id,
                   std::shared_ptr<consensus::StateChangeContext> context);

  void NotifyConfigChangeToStatefulServices(const TabletId& tablet_id) EXCLUDES(mutex_);

  // Marks tablet with 'tablet_id' dirty.
  // Used for state changes outside of the control of TsTabletManager, such as consensus role
  // changes.
  void MarkTabletDirty(const TabletId& tablet_id,
                       std::shared_ptr<consensus::StateChangeContext> context);

  // MarkTabletDirty for a change with no consensus event behind it (a tier migration event), so
  // the stateful-service callbacks that follow a consensus change are not run.
  void MarkTabletReportDirty(const TabletId& tablet_id,
                             std::shared_ptr<consensus::StateChangeContext> context);

  void MarkTabletBeingRemoteBootstrapped(const TabletId& tablet_id, const TableId& table_id);

  void UnmarkTabletBeingRemoteBootstrapped(const TabletId& tablet_id, const TableId& table_id);

  // Returns the number of tablets in the "dirty" map, for use by unit tests.
  size_t TEST_GetNumDirtyTablets() const;

  // Return the number of tablets in RUNNING or BOOTSTRAPPING state.
  int GetNumLiveTablets() const;

  // Return the number of tablets for which this ts is a leader.
  int GetLeaderCount() const;

  // Set the number of tablets which are waiting to be bootstrapped and can go to RUNNING
  // state in the response proto. Also set the total number of runnable tablets on this tserver.
  // If the tablet manager itself is not initialized, then INT_MAX is set for both.
  Status GetNumTabletsPendingBootstrap(IsTabletServerReadyResponsePB* resp) const;

  Status RunAllLogGC();

  // Creates and updates the map of table to the set of tablets assigned per table per disk
  // for both data and wal directories.
  //
  // 'target_tier' (e.g. from a tablespace's storage_tier) restricts data-directory candidates
  // to disks tagged with that tier (see FsManager::GetDataRootDirsForTier), so the tablet's
  // home dir lands on the requested tier. When empty, this defaults to kDefaultStorageTier
  // ("ssd") rather than spreading across every configured disk regardless of tier -- see
  // storage_tier.h. WAL directory selection is always tier-agnostic, since WAL dirs are not
  // part of tier_paths. By default, WAL lives on the fastest tier with disks ("ssd").
  void GetAndRegisterDataAndWalDir(FsManager* fs_manager,
                                   const std::string& table_id,
                                   const TabletId& tablet_id,
                                   std::string* data_root_dir,
                                   std::string* wal_root_dir,
                                   const std::string& target_tier = std::string());

  // Tiered Storage.
  // Returns the path_id (index into RaftGroupMetadata::tier_paths() / RocksDB db_paths) of the
  // least-loaded disk within target_tier for the given tablet. Uses the same per-table then
  // per-drive min-count policy as GetAndRegisterDataAndWalDir, but restricts the candidate set
  // to data roots tagged with target_tier in FsManager (from --fs_data_dirs parsing).
  //
  // The AlterTabletTier RPC handler calls this for a request that names a different tier than
  // the persisted one, and for the same tier when IsTargetTierPathIdValid rejects the persisted
  // path_id; the migration's moves then target the returned path_id.
  //
  // This call is read-only: it only reads table_data_assignment_map_ / data_dirs_per_drive_
  // (via PickMinLoadDataRootUnlocked) and does not write to them. Callers that actually
  // place data on the returned path_id (e.g. after a successful ScheduleDBPathMove) are
  // responsible for calling RegisterDataAndWalDir themselves to commit the assignment, so later
  // calls to this function and to GetAndRegisterDataAndWalDir see accurate load counts.
  //
  // Returns NotFound if no data roots are configured for target_tier on this node.
  Result<uint32_t> SelectPathIdForTier(
      const tablet::RaftGroupMetadata& meta,
      const std::string& table_id,
      const std::string& target_tier) EXCLUDES(dir_assignment_mutex_);

  // Tiered storage: whether path_id can be trusted as a target_tier disk for this tablet on this
  // node. A persisted (target_storage_tier, target_tier_path_id) pair is the cached resolution
  // from a prior AlterTabletTier/creation, only trustworthy on the node that wrote it, so:
  //   - path_id must be a real entry in meta's tier_paths.
  //   - that entry's tier must equal target_tier (catches stale ids after e.g. a split child got
  //     a different tier_paths layout than its parent).
  //   - that entry's data root must still be configured for target_tier on this node (catches
  //     disks removed from --fs_data_dirs or relabeled to a different tier).
  // Read-only: ResolveTargetTierPathId repairs what this rejects at tablet open, and the
  // AlterTabletTier handler re-resolves instead, so the tablet's guarded write stays the only
  // writer of an open tablet's target. A caller that read the pair itself passes the values it
  // read, so what it validates is what it goes on to use.
  bool IsTargetTierPathIdValid(
      const tablet::RaftGroupMetadata& meta, const std::string& target_tier,
      uint32_t path_id) const;
  // The same for meta's own persisted pair; false when no target tier is persisted.
  bool IsTargetTierPathIdValid(const tablet::RaftGroupMetadata& meta) const;

  // Tiered storage: repairs and returns the path_id this tablet's regular DB should target for
  // new flushes/compactions. Run on every load (OpenTablet). If IsTargetTierPathIdValid rejects
  // the persisted path_id, re-resolves via SelectPathIdForTier and persists the repair so this
  // does not need to happen again on the next load. If the tier has no disks on this node at
  // all, returns 0 without touching the persisted value, so the intent survives until a disk for
  // that tier reappears. OpenTablet uses only the status of that result: the regular DB still
  // opens with the stale path_id, so flushes, compaction output and reconciler passes keep
  // targeting its directory until then (follow-up work); only the AlterTabletTier handler, via
  // IsTargetTierPathIdValid, declines to trust it. With tiered storage disabled, returns 0 and
  // clears a persisted path_id, again leaving target_storage_tier alone.
  Result<uint32_t> ResolveTargetTierPathId(const tablet::RaftGroupMetadataPtr& meta)
      EXCLUDES(dir_assignment_mutex_);
  // Updates the map of table to the set of tablets assigned per table per disk
  // for both of the given data and wal directories.
  void RegisterDataAndWalDir(FsManager* fs_manager,
                            const std::string& table_id,
                            const TabletId& tablet_id,
                            const std::string& data_root_dir,
                            const std::string& wal_root_dir);
  // Removes the tablet id assigned to the table and disk pair for both the data and WAL directory
  // as pointed by the data and wal directory map.
  void UnregisterDataWalDir(const std::string& table_id,
                            const TabletId& tablet_id,
                            const std::string& data_root_dir,
                            const std::string& wal_root_dir);

  bool IsTabletInTransition(const TabletId& tablet_id) const;

  TabletServer* server() const { return server_; }

  MemoryMonitor* memory_monitor() { return tablet_options_.memory_monitor.get(); }

  TabletMemoryManager* tablet_memory_manager() { return mem_manager_.get(); }

  FullCompactionManager* full_compaction_manager() { return full_compaction_manager_.get(); }

  TierMigrationReconciler* tier_migration_reconciler() { return tier_migration_reconciler_.get(); }

  docdb::LocalWaitingTxnRegistry* waiting_txn_registry() { return waiting_txn_registry_.get(); }

  Status UpdateSnapshotsInfo(const master::TSSnapshotsInfoPB& info);

  // Background task that verifies the data on each tablet for consistency.
  void VerifyTabletData();

  // Background task that recomputes each tablet's DocDB SST statistics aggregate. The poller only
  // hands the sweep to sst_stats_resync_pool_; ResyncSstStatsForAllTablets is the sweep itself.
  void ResyncSstStats();
  void ResyncSstStatsForAllTablets();

  // Background task that emits metrics.
  void EmitMetrics();

  // Background task that Retires old metrics.
  void CleanupOldMetrics();

  client::YBClient& client();

  const std::shared_future<client::YBClient*>& client_future();

  tablet::TabletOptions* TEST_tablet_options() { return &tablet_options_; }

  struct ClearRocksDBCacheResult {
    // Unset when the block cache is disabled.
    std::optional<size_t> block_cache_evicted_bytes;
    size_t table_readers_evicted = 0;
  };

  // Closes every tablet's open table readers, then evicts every unreferenced entry from the shared
  // RocksDB block cache.
  ClearRocksDBCacheResult ClearRocksDBCache();

  // Trigger admin full compactions concurrently on the provided tablets.
  // should_wait determines whether this function is asynchronous or not.
  Status TriggerAdminCompaction(const TabletPtrs& tablets, const AdminCompactionOptions& options);

  // Create Metadata cache atomically and return the metadata cache object.
  client::YBMetaDataCache* CreateYBMetaDataCache();

  // Get the metadata cache object.
  client::YBMetaDataCache* YBMetaDataCache() const;

  MetricRegistry* TEST_metric_registry() const { return metric_registry_; }

  uint64_t TEST_BootstrapWallClockTimeUs() const {
    return ts_bootstrap_wall_clock_time_us_->value();
  }

  uint64_t TEST_StartupTabletsPendingBootstrap() const {
    return ts_startup_tablets_pending_bootstrap_->value();
  }

  // Returns the last snapshot hybrid time tracked for `schedule_id` from the most recent master
  // heartbeat response, or HybridTime::kMin if the schedule is not (yet) known to this tserver.
  HybridTime TEST_LastSnapshotHybridTime(const SnapshotScheduleId& schedule_id) const
      EXCLUDES(snapshot_schedule_info_mutex_);

  // Creates or reopens the tserver-local copy of the master system catalog tablet and returns its
  // peer, started as the only voter of its own Raft group. Sets committed_op_id to the last
  // committed op id of the copy's log as opened, before the copy appends any entry of its own. On
  // failure no peer of the copy is left running.
  //
  // The peer is deliberately not registered in tablet_map_: every tablet in that map is reported
  // to master in the heartbeat tablet report, and master's report processing would treat a
  // tserver-hosted replica of the system catalog tablet as a stray one and order it deleted.
  // Nothing else on this tserver can therefore resolve it by tablet id; the only handle on it is
  // the returned peer, held by LocalCatalogCopy.
  //
  // When the local copy already exists on disk in a servable state and force_reseed is false, it
  // is reopened without contacting the source. Otherwise its data is deleted and a fresh copy is
  // fetched by remote bootstrap from source_tablet_id on the peer at source_addr.
  Result<std::shared_ptr<tablet::TabletPeer>> OpenOrCreateLocalCatalogTablet(
      const TabletId& local_tablet_id, const TabletId& source_tablet_id,
      const PeerId& source_uuid, const HostPort& source_addr, bool force_reseed,
      OpId* committed_op_id);

  // Shuts the local copy down and deletes its data, WAL, consensus metadata and superblock.
  Status DeleteLocalCatalogTablet(
      const TabletId& local_tablet_id, const std::shared_ptr<tablet::TabletPeer>& peer);

  // Elects the tserver-local copy of the master system catalog tablet leader of its own
  // single-peer group, unless its failure detector has already done so.
  Status MakeLocalCatalogTabletLeader(const tablet::TabletPeerPtr& tablet_peer);

 private:
  FRIEND_TEST(TsTabletManagerTest, TestTombstonedTabletsAreUnregistered);
  friend class ComputeDbHistoryRetentionPinCutoffTest;
  friend class ::yb::XClusterSafeTimeTest;

  // Flag specified when registering a TabletPeer.
  enum RegisterTabletPeerMode {
    NEW_PEER,
    REPLACEMENT_PEER
  };

  typedef std::unordered_set<TabletId> TabletIdUnorderedSet;

  // Maps directory to set of tablets (IDs) using that directory.
  typedef std::map<std::string, TabletIdUnorderedSet> TabletIdSetByDirectoryMap;

  // This is a map that takes a table id and maps it to a map of directory and
  // set of tablets using that directory.
  typedef std::unordered_map<TableId, TabletIdSetByDirectoryMap> TableDiskAssignmentMap;

  // Each tablet report is assigned a sequence number, so that subsequent
  // tablet reports only need to re-report those tablets which have
  // changed since the last report. Each tablet tracks the sequence
  // number at which it became dirty.
  struct TabletReportState {
    uint32_t change_seq;
  };
  typedef std::unordered_map<std::string, TabletReportState> DirtyMap;

  // Bounds a per-database history cutoff derived from the cluster-global history retention pin.
  // The returned cutoff is the timestamp below which history is compactable (history at or
  // after it is retained). It is bounded so that:
  //   * we never compact history newer than the minimum safety window (cutoff <= safety_window)
  //   * we always allow compaction of history older than the hard cap (cutoff >= hard_cap), so a
  //     single long-running transaction cannot block history retention forever.
  // When there is no pin, only the safety window applies.
  HybridTime ComputeDbHistoryRetentionPinCutoff(
    HybridTime now, uint32_t db_oid, tablet::RaftGroupMetadata* metadata) const;

  // Returns Status::OK() iff state_ == MANAGER_RUNNING.
  Status CheckRunningUnlocked(std::optional<TabletServerErrorPB::Code>* error_code) const
      REQUIRES_SHARED(mutex_);

  // Registers the start of a tablet state transition by inserting the tablet
  // id and reason string into the transition_in_progress_ map.
  // 'reason' is a string included in the Status return when there is
  // contention indicating why the tablet is currently already transitioning.
  // Returns IllegalState if the tablet is already "locked" for a state
  // transition by some other operation.
  // On success, returns OK and populates 'deleter' with an object that removes
  // the map entry on destruction.
  Status StartTabletStateTransition(
      const TabletId& tablet_id, const std::string& reason,
      scoped_refptr<TransitionInProgressDeleter>* deleter);

  // Registers the start of a table state transition with "creating tablet" reason.
  // See StartTabletStateTransition.
  Result<scoped_refptr<TransitionInProgressDeleter>> StartTabletStateTransitionForCreation(
      const TabletId& tablet_id);

  // Open a tablet meta from the local file system by loading its superblock.
  Status OpenTabletMeta(const TabletId& tablet_id,
                        scoped_refptr<tablet::RaftGroupMetadata>* metadata);

  // Open a tablet whose metadata has already been loaded/created.
  // This method does not return anything as it can be run asynchronously.
  // Upon completion of this method the tablet should be initialized and running.
  // If something wrong happened on bootstrap/initialization the relevant error
  // will be set on TabletPeer along with the state set to FAILED.
  //
  // The tablet must be registered and an entry corresponding to this tablet
  // must be put into the transition_in_progress_ map before calling this
  // method. A TransitionInProgressDeleter must be passed as 'deleter' into
  // this method in order to remove that transition-in-progress entry when
  // opening the tablet is complete (in either a success or a failure case).
  // 'split_child_flushed_op_id' is set only by ApplyTabletSplit, which opens the split child
  // before it has replicated any writes of its own. The child then copies the parent's retryable
  // requests, and its bootstrap state file holds them up to 'split_child_flushed_op_id'.
  void OpenTablet(const scoped_refptr<tablet::RaftGroupMetadata>& meta,
                  const scoped_refptr<TransitionInProgressDeleter>& deleter,
                  std::optional<OpId> split_child_flushed_op_id);

  // Bootstraps and starts tablet_peer. Split out of OpenTablet so that the tserver-local copy of
  // the master system catalog tablet, whose peer is not in tablet_map_, can be opened by the same
  // code. private_copy is set for that copy: its consensus config is forced back to this server
  // alone after the log replay, because the replayed log carries the source group's config
  // changes; its consensus starts at the last committed entry of the replayed log, dropping the
  // uncommitted tail; and its Tablet is built as a system catalog tablet so that it gets the
  // transaction participant that resolves the catalog transactions in that log.
  void OpenTabletPeer(
      const scoped_refptr<tablet::RaftGroupMetadata>& meta,
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      const scoped_refptr<TransitionInProgressDeleter>& deleter,
      bool private_copy,
      std::optional<OpId> split_child_flushed_op_id = std::nullopt,
      OpId* private_copy_committed_op_id = nullptr);

  // Open a tablet whose metadata has already been loaded.
  void BootstrapAndInitTablet(const scoped_refptr<tablet::RaftGroupMetadata>& meta,
                              std::shared_ptr<tablet::TabletPeer>* peer);

  // Add the tablet to the tablet map.
  // 'mode' specifies whether to expect an existing tablet to exist in the map.
  // If mode == NEW_PEER but a tablet with the same name is already registered,
  // or if mode == REPLACEMENT_PEER but a tablet with the same name is not
  // registered, a FATAL message is logged, causing a process crash.
  // Calls to this method are expected to be externally synchronized, typically
  // using the transition_in_progress_ map.
  Status RegisterTablet(const TabletId& tablet_id,
                        const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
                        RegisterTabletPeerMode mode);

  Status RegisterTabletUnlocked(const TabletId& tablet_id,
                                const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
                                RegisterTabletPeerMode mode) REQUIRES(mutex_);

  // Create and register a new TabletPeer, given tablet metadata.
  // Calls RegisterTablet() with the given 'mode' parameter after constructing
  // the TablerPeer object. See RegisterTablet() for details about the
  // semantics of 'mode' and the locking requirements.
  Result<std::shared_ptr<tablet::TabletPeer>> CreateAndRegisterTabletPeer(
      const scoped_refptr<tablet::RaftGroupMetadata>& meta,
      RegisterTabletPeerMode mode,
      MarkDirtyAfterRegister mark_dirty_after_register = MarkDirtyAfterRegister::kFalse);

  // Returns either table_data_assignment_map_ or table_wal_assignment_map_ depending on dir_type.
  TableDiskAssignmentMap* GetTableDiskAssignmentMapUnlocked(TabletDirType dir_type);

  // Returns assigned root dir of specified type for specified table and tablet.
  // If root dir is not registered for the specified table_id and tablet_id combination - returns
  // error.
  Result<const std::string&> GetAssignedRootDirForTablet(
      TabletDirType dir_type, const TableId& table_id, const TabletId& tablet_id);

  // Helper to generate the report for a single tablet.
  void CreateReportedTabletPB(const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
                              master::ReportedTabletPB* reported_tablet);

  // Mark that the provided TabletPeer's state has changed. That should be taken into
  // account in the next report.
  //
  // NOTE: requires that the caller holds the lock.
  void MarkDirtyUnlocked(const TabletId& tablet_id,
                         std::shared_ptr<consensus::StateChangeContext> context) REQUIRES(mutex_);

  // This function is a indirection for running on a thread pool.
  void HandleNonReadyTabletOnStartup(
      const scoped_refptr<tablet::RaftGroupMetadata>& meta,
      const scoped_refptr<TransitionInProgressDeleter>& deleter);

  // Handle the case on startup where we find a tablet that is not in ready state. Generally, we
  // tombstone the replica.
  Status DoHandleNonReadyTabletOnStartup(
      const tablet::RaftGroupMetadataPtr& meta,
      const scoped_refptr<TransitionInProgressDeleter>& deleter);

  Status CleanUpSubtabletIfExistsOnDisk(
      const tablet::RaftGroupMetadata& source_tablet_meta, const TabletId& tablet_id, Env* env);

  Status StartSubtabletsSplit(
      const tablet::RaftGroupMetadata& source_tablet_meta, SplitTabletsCreationMetadata* tcmetas);

  Status DoApplyCloneTablet(
      tablet::CloneOperation* operation, log::Log* raft_log,
      std::optional<consensus::RaftConfigPB> committed_raft_config);

  // Creates tablet peer and schedules opening the tablet.
  // See CreateAndRegisterTabletPeer and OpenTablet.
  void CreatePeerAndOpenTablet(
      const tablet::RaftGroupMetadataPtr& meta,
      const scoped_refptr<TransitionInProgressDeleter>& deleter,
      std::optional<OpId> split_child_flushed_op_id);

  TSTabletManagerStatePB state() const {
    SharedLock<RWMutex> lock(mutex_);
    return state_;
  }

  // Lock-free check that StartShutdown has been entered on this tablet manager. Flips once
  // from false to true at the top of StartShutdown and stays true afterward. Intended as a
  // cancellation signal for long-running operations (e.g. remote bootstrap verification)
  // that must exit promptly so shutdown can drain `remote_bootstrap_clients_` inside its
  // 30s deadline.
  bool IsShutdownStarted() const {
    return shutdown_started_.load(std::memory_order_acquire);
  }

  bool ClosingUnlocked() const REQUIRES_SHARED(mutex_);

  bool IsOperational() const EXCLUDES(mutex_);

  // Initializes the RaftPeerPB for the local peer.
  // Guaranteed to include both uuid and last_seen_addr fields.
  // Crashes with an invariant check if the RPC server is not currently in a
  // running state.
  void InitLocalRaftPeerPB();

  std::string LogPrefix() const;

  std::string TabletLogPrefix(const TabletId& tablet_id) const;

  // Deletes leftover remote bootstrap checkpoint dirs and fills startup_vector_index_storages_.
  void ScanTabletDataDirsOnStartup();

  // Deletes the startup_vector_index_storages_ entries of tablets that are not in tablet_dir_names
  // (base names of the loaded tablets' RocksDB dirs) and whose RocksDB dir is gone: tablets dropped
  // with storages they did not list, since DeleteTabletData destroys only the listed ones. Called
  // from Init, before RPC services start, so no tablet can be created meanwhile.
  void DeleteStartupVectorIndexStoragesOfDeletedTablets(
      const std::unordered_set<std::string>& tablet_dir_names);

  // Deletes the startup_vector_index_storages_ entries of meta's tablet that meta does not list. A
  // crash during a restore, or a restore on a build before #35006, leaves such storages. Called
  // before the peer starts, so no operation can add an index meanwhile, and for a tablet that
  // bootstraps, after bootstrap: Tablet::AddTableInMemory creates the storage of a new index before
  // the superblock listing it is flushed, and replay adds such an index back if its ADD_TABLE is
  // known committed. One applied before its commit was logged stays pending until the peer starts,
  // so the sweep deletes its storage, and applying it creates the storage again and backfills it.
  void DeleteStartupUnlistedVectorIndexStorages(const tablet::RaftGroupMetadata& meta);

  void LogCacheGC(MemTracker* log_cache_mem_tracker, size_t required);

  // Check that the the global and per-table RBS limits are respected if flags
  // TEST_crash_if_remote_bootstrap_sessions_greater_than and
  // TEST_crash_if_remote_bootstrap_sessions_per_table_greater_than are non-zero.
  // Used only for tests.
  void MaybeDoChecksForTests(const TableId& table_id) REQUIRES_SHARED(mutex_);

  void CleanupSplitTablets();

  // Steps down every leader on this TServer while its tablets must not lead (see
  // PersistenceGate::ShouldRelinquishLeadership).  Runs on the scheduler; the step-downs run on
  // the Raft pool, in StepDownLocalLeaders.
  void RelinquishLeadershipIfNeeded();
  void StepDownLocalLeaders();

  docdb::HistoryCutoff AllowedHistoryCutoff(tablet::RaftGroupMetadata* metadata);

  // The allowed history cutoff of the tserver-local copy of the master system catalog tablet. The
  // copy holds master's system catalog, so it follows the retention master applies to that data,
  // timestamp_syscatalog_history_retention_interval_sec, rather than the user tablet retention.
  docdb::HistoryCutoff LocalCatalogAllowedHistoryCutoff();


  template <class Key>
  Result<tablet::TabletPeerPtr> DoGetServingTablet(const Key& tablet_id) const;

  template <class Key>
  tablet::TabletPeerPtr DoLookupTablet(const Key& tablet_id) const;

  template <class Key>
  Result<tablet::TabletPeerPtr> DoGetTablet(const Key& tablet_id) const;

  // Same as LookupTablet but doesn't acquired the shared lock.
  template <class Key>
  tablet::TabletPeerPtr LookupTabletUnlocked(const Key& tablet_id) const REQUIRES_SHARED(mutex_);

  void PollWaitingTxnRegistry();

  void FlushDirtySuperblocks();

  void EnterQuiescentModeForIdleTablets();

  // Helper functions to reduce code duplication between RemoteBootstrap and RemoteSnapshotTransfer
  // flows.
  typedef std::unordered_map<std::string, int> RemoteSessionSourceAddresses;
  struct RemoteClients {
    RemoteSessionSourceAddresses source_addresses_;
    int32_t num_clients_ = 0;
  };

  // Registers remote client by incrementing num concurrent clients and adding private_addr to
  // source address map. Proceeds to call CheckStateAndLookupTabletUnlocked and the callback before
  // returning the result of the tablet lookup if successful.
  Result<tablet::TabletPeerPtr> RegisterRemoteClientAndLookupTablet(
      const TabletId& tablet_id, const std::string& private_addr, const std::string& log_prefix,
      RemoteClients* remote_clients,
      std::function<Status()> callback = [] { return Status::OK(); });

  void WaitForRemoteSessionsToEnd(
      TabletRemoteSessionType session_type, const std::string& debug_session_string) const
      EXCLUDES(mutex_);

  void DecrementRemoteSessionCount(const std::string& private_addr, RemoteClients* remote_clients);

  // Checks ClosingUnlocked and then returns the result of LookupTabletUnlocked.
  template <class Key>
  Result<tablet::TabletPeerPtr> CheckStateAndLookupTabletUnlocked(
      const Key& tablet_id, const std::string& log_prefix) const REQUIRES_SHARED(mutex_);

  template <class RemoteClient>
  std::unique_ptr<RemoteClient> InitRemoteClient(
      const std::string& log_prefix, const TabletId& tablet_id, const PeerId& source_uuid,
      const std::string& source_addr, const std::string& debug_session_string,
      std::function<bool()> is_cancelled = {});

  void UpdateCompactFlushRateLimitBytesPerSec();
  void UpdateAllowCompactionFailures();
  void UpdateVectorIndexCompactionLimit();

  // Returns the data root from candidate_dirs with the fewest tablets for table_id (tie-break:
  // fewest tablets overall on that drive). candidate_dirs must be a subset of the dirs tracked in
  // table_data_assignment_map_. Caller must hold dir_assignment_mutex_.
  //
  // extra_counts, if non-empty, is added on top of the per-table count for each candidate dir
  // before comparing -- see CountMigrationTargets, which is how SelectPathIdForTier accounts for
  // tablets that were *migrated* onto a disk (as opposed to created there), since those never
  // touch table_data_assignment_map_.
  std::string PickMinLoadDataRootUnlocked(
      const std::string& table_id,
      const std::vector<std::string>& candidate_dirs,
      const std::unordered_map<std::string, size_t>& extra_counts = {})
      REQUIRES(dir_assignment_mutex_);

  // Tiered storage: counts, for table_id, how many currently-loaded tablets have a persisted
  // migration target (target_storage_tier/target_tier_path_id) resolving to each of
  // candidate_dirs. table_data_assignment_map_ only tracks each tablet's *home* dir, so without
  // this a repeated AlterTabletTier call would keep "seeing" an empty disk and piling every
  // migrated tablet of a table onto the same one. Must be called without holding
  // dir_assignment_mutex_ (it walks tablet_map_ via GetTabletPeersWithTableId, which takes the
  // separate mutex_).
  std::unordered_map<std::string, size_t> CountMigrationTargets(
      const std::string& table_id, const std::vector<std::string>& candidate_dirs) const
      EXCLUDES(dir_assignment_mutex_);

  rpc::ThreadPool* VectorIndexThreadPool(tablet::VectorIndexThreadPoolType type);
  PriorityThreadPoolTokenPtr VectorIndexCompactionToken();

  const CoarseTimePoint start_time_;

  FsManager* const fs_manager_;

  TabletServer* server_;

  // Created in Init, before any tablet peer.  Every tablet peer points at it, so it must outlive
  // their use of it: all peers are shut down (see CompleteShutdown) before this manager is
  // destroyed.
  std::unique_ptr<tablet::PersistenceGate> persistence_gate_;

  // Given to every TabletPeer: refuses YSQL writes and commits whose session's YSQL lease epoch
  // was revoked, or while this TServer's YSQL lease is not live.
  tablet::YsqlLeaseCheckFunc ysql_lease_check_;

  consensus::RaftPeerPB local_peer_pb_;

  using TabletMap = std::unordered_map<
      TabletId, std::shared_ptr<tablet::TabletPeer>, StringHash, std::equal_to<void>>;

  // Lock protecting tablet_map_, dirty_tablets_, state_, tablets_blocked_from_lb_,
  // tablets_being_remote_bootstrapped_, remote_bootstrap_clients_ and snapshot_transfer_clients_.
  mutable RWMutex mutex_;

  // Map from tablet ID to tablet
  TabletMap tablet_map_ GUARDED_BY(mutex_);
  // A cache of the most recently deleted tablets. Only includes tablets deleted with argument
  // TABLET_DATA_DELETED. Used to reject certain requests on recently deleted tablets, such as
  // StartRemoteBootstrap.
  LRUCache<TabletId> deleted_tablet_ids_ GUARDED_BY(mutex_);

  // Map from table ID to count of children in data and wal directories.
  TableDiskAssignmentMap table_data_assignment_map_ GUARDED_BY(dir_assignment_mutex_);
  TableDiskAssignmentMap table_wal_assignment_map_ GUARDED_BY(dir_assignment_mutex_);
  std::unordered_map<std::string, size_t> data_dirs_per_drive_ GUARDED_BY(dir_assignment_mutex_);
  std::unordered_map<std::string, size_t> wal_dirs_per_drive_ GUARDED_BY(dir_assignment_mutex_);
  mutable std::mutex dir_assignment_mutex_;

  // Map of tablet ids -> reason strings where the keys are tablets whose
  // bootstrap, creation, or deletion is in-progress
  TransitionInProgressMap transition_in_progress_ GUARDED_BY(transition_in_progress_mutex_);
  mutable std::mutex transition_in_progress_mutex_;

  // Paths of the vector index storages ("<tablet dir>.vi-*") found at startup, keyed by the base
  // name of the tablet's RocksDB dir.
  std::unordered_map<std::string, std::vector<std::string>> startup_vector_index_storages_
      GUARDED_BY(startup_vector_index_storages_mutex_);
  std::mutex startup_vector_index_storages_mutex_;

  // Tablets to include in the next tablet report. When a tablet is added/removed/added
  // locally and needs to be reported to the master, an entry is added to this map.
  // Tablets aren't removed from this Map until the Master acknowledges it in response.
  DirtyMap dirty_tablets_ GUARDED_BY(mutex_);

  typedef std::set<TabletId> TabletIdSet;

  TabletIdSet tablets_being_remote_bootstrapped_ GUARDED_BY(mutex_);

  TabletIdSet tablets_blocked_from_lb_ GUARDED_BY(mutex_);

  // Used to keep track of the number of concurrent remote bootstrap sessions per table.
  std::unordered_map<TableId, TabletIdSet> tablets_being_remote_bootstrapped_per_table_;

  // Next tablet report seqno.
  uint32_t next_report_seq_ GUARDED_BY(mutex_) = 0;

  // Limit on the number of tablets to send in a single report.
  int32_t report_limit_ GUARDED_BY(mutex_) = std::numeric_limits<int32_t>::max();

  MetricRegistry* metric_registry_;

  TSTabletManagerStatePB state_ GUARDED_BY(mutex_);

  // Lock-free mirror of state_ transitioning to MANAGER_QUIESCING. See IsShutdownStarted.
  std::atomic<bool> shutdown_started_{false};

  // OpenOrCreateLocalCatalogTablet calls in progress. StartShutdown waits for them to return
  // before it shuts down what an open uses.
  std::mutex local_catalog_open_mutex_;
  std::condition_variable local_catalog_open_cv_;
  int local_catalog_opens_ GUARDED_BY(local_catalog_open_mutex_) = 0;

  // Thread pool used to perform fsync operations corresponding to log::Log of each tablet_peer
  std::unique_ptr<ThreadPool> log_sync_pool_;

  // Thread pool used to open the tablets async, whether bootstrap is required or not.
  std::unique_ptr<ThreadPool> open_tablet_pool_;

  // Thread pool for preparing transactions, shared between all tablets.
  std::unique_ptr<ThreadPool> tablet_prepare_pool_;

  // Thread pool for apply transactions, shared between all tablets.
  std::unique_ptr<ThreadPool> apply_pool_;

  // Thread pool for Raft-related operations, shared between all tablets.
  std::unique_ptr<ThreadPool> raft_pool_;

  // Thread pool for Raft replication callback operations.
  std::unique_ptr<rpc::ThreadPool> raft_notifications_pool_;

  // Bounded process-wide pool for physical tablet snapshot directory cleanup.
  std::unique_ptr<ThreadPool> snapshot_cleanup_pool_;
  std::unique_ptr<TabletFlusher> tablet_flusher_;

  // Thread pool for appender threads, shared between all tablets.
  std::unique_ptr<ThreadPool> append_pool_;

  // Thread pool for log allocation threads, shared between all tablets.
  std::unique_ptr<ThreadPool> allocation_pool_;

  // Thread pool for read ops, that are run in parallel, shared between all tablets.
  std::unique_ptr<ThreadPool> read_pool_;

  // Thread pool for flushing retryable requests.
  std::unique_ptr<ThreadPool> flush_bootstrap_state_pool_;

  // Thread pool for manually triggering full compactions for tablets, either via schedule
  // of tablets created from a split.
  // This is used by a tablet method to schedule compactions on the child tablets after
  // a split so each tablet has a reference to this pool.
  std::unique_ptr<ThreadPool> full_compaction_pool_;

  // Thread pool for admin triggered compactions for tablets.
  std::unique_ptr<ThreadPool> admin_triggered_compaction_pool_;

  std::unique_ptr<ThreadPool> waiting_txn_pool_;

  std::unique_ptr<rpc::Poller> tablets_cleaner_;

  // Used for verifying tablet data integrity.
  std::unique_ptr<rpc::Poller> verify_tablet_data_poller_;

  // Used for verifying tablet metadata data integrity.
  std::unique_ptr<TabletMetadataValidator> tablet_metadata_validator_;

  std::unique_ptr<rpc::Poller> metrics_emitter_;

  // Used for cleaning up old metrics.
  std::unique_ptr<rpc::Poller> metrics_cleaner_;

  std::unique_ptr<rpc::Poller> relinquish_leadership_poller_;

  // Whether StepDownLocalLeaders is queued or running; at most one is.
  std::atomic<bool> relinquish_leadership_running_{false};

  // When StepDownLocalLeaders last asked this TServer's leader of each tablet to step down.  Never
  // pruned: an entry is a few dozen bytes per tablet this TServer has led.  Used only by
  // StepDownLocalLeaders, which runs one at a time.
  std::unordered_map<TabletId, CoarseTimePoint> relinquish_step_down_requests_;

  // Updates the metrics for the amount of active (non-retention / snapshot-related) and total data
  // on the server, accounting for hardlinks.
  std::unique_ptr<TsDataSizeMetrics> ts_data_size_metrics_;
  std::unique_ptr<rpc::Poller> data_size_metric_updater_;

  // Recomputes each tablet's DocDB SST statistics aggregate from its whole live file set. The
  // sweep reads a properties block per SST file not already in the table cache, so it runs on its
  // own thread rather than on the messenger scheduler's IO threads, which also dispatch RPCs.
  // Both are null unless the collector is enabled.
  std::unique_ptr<rpc::Poller> sst_stats_resync_poller_;
  std::unique_ptr<ThreadPool> sst_stats_resync_pool_;
  // Set while a sweep is queued or running, so that a sweep outlasting the interval does not
  // accumulate duplicate passes behind it.
  std::atomic<bool> sst_stats_resync_active_{false};

  std::unique_ptr<docdb::LocalWaitingTxnRegistry> waiting_txn_registry_;

  std::unique_ptr<rpc::Poller> waiting_txn_registry_poller_;

  // For block cache and memory monitor shared across tablets
  tablet::TabletOptions tablet_options_;

  std::unique_ptr<consensus::MultiRaftManager> multi_raft_manager_;

  TabletPeers shutting_down_peers_;

  std::shared_ptr<TabletMemoryManager> mem_manager_;

  RemoteClients remote_bootstrap_clients_ GUARDED_BY(mutex_);
  RemoteClients snapshot_transfer_clients_ GUARDED_BY(mutex_);

  // Gauge to monitor applied split operations.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_split_op_apply_;

  // Gauge to monitor the total time to open all tablets' metadata.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_open_metadata_time_us_;

  // Gauge to monitor the wall-clock time to bootstrap all tablets during startup.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_bootstrap_wall_clock_time_us_;

  // Gauge to monitor the number of startup tablets that have not finished bootstrapping yet.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_startup_tablets_pending_bootstrap_;

  // Gauge to monitor post-split compactions that have been started.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_post_split_compaction_added_;

  // Gauge for the count of live tablet peers running on this TServer
  scoped_refptr<yb::AtomicGauge<uint32_t>> ts_live_tablet_peers_metric_;

  // Gauge for the number of tablet peers this TServer can support
  scoped_refptr<yb::AtomicGauge<int64_t>> ts_supportable_tablet_peers_metric_;

  // Gauge tracking number of peers on this tserver actively undergoing RBS.
  scoped_refptr<yb::AtomicGauge<uint64_t>> num_tablet_peers_undergoing_rbs_;

  struct SnapshotScheduleInfo {
    HybridTime last_snapshot_ht;
    uint64_t retention_duration_sec = 0;
  };

  mutable simple_spinlock snapshot_schedule_info_mutex_;
  std::unordered_map<SnapshotScheduleId, SnapshotScheduleInfo, SnapshotScheduleIdHash>
      snapshot_schedule_info_
      GUARDED_BY(snapshot_schedule_info_mutex_);
  // Store snapshot schedules that were missing on previous calls to AllowedHistoryCutoff.
  std::unordered_map<SnapshotScheduleId, int64_t, SnapshotScheduleIdHash>
      missing_snapshot_schedules_
      GUARDED_BY(snapshot_schedule_info_mutex_);
  int64_t snapshot_schedules_version_ GUARDED_BY(snapshot_schedule_info_mutex_) = 0;
  HybridTime last_restorations_update_ht_ GUARDED_BY(snapshot_schedule_info_mutex_);

  // Background task for periodically flushing the superblocks.
  std::unique_ptr<BackgroundTask> superblock_flush_bg_task_;

  std::unique_ptr<BackgroundTask> quiescent_tablets_bg_task_;

  struct QuiescentCheck {
    CoarseTimePoint time;
    tablet::TabletPeerWeakPtr peer;

    // Reversed, so that the top of the priority queue is the earliest check.
    bool operator<(const QuiescentCheck& rhs) const {
      return time > rhs.time;
    }
  };

  std::mutex quiescent_checks_mutex_;
  // Tablets ordered by the time when they could enter the quiescent mode.
  std::priority_queue<QuiescentCheck> quiescent_checks_ GUARDED_BY(quiescent_checks_mutex_);

  std::unique_ptr<FullCompactionManager> full_compaction_manager_;

  std::unique_ptr<TierMigrationReconciler> tier_migration_reconciler_;

  std::shared_mutex service_registration_mutex_;
  std::unordered_map<StatefulServiceKind, ConsensusChangeCallback> service_consensus_change_cb_;

  // Metadata cache used by write operations for index requests processing.
  simple_spinlock metadata_cache_spinlock_;
  std::shared_ptr<client::YBMetaDataCache> metadata_cache_holder_;
  std::atomic<client::YBMetaDataCache*> metadata_cache_;

  std::vector<FlagCallbackRegistration> flag_callbacks_;

  std::string allow_compaction_failures_for_tablet_ids_ GUARDED_BY(mutex_);

  std::mutex vector_index_thread_pool_mutex_;
  std::array<AtomicUniquePtr<rpc::ThreadPool>, tablet::kVectorIndexThreadPoolTypeMapSize>
      vector_index_thread_pools_;
  hnsw::BlockCachePtr vector_index_block_cache_;
  PriorityThreadPoolTokenPtr vector_index_compaction_token_
      GUARDED_BY(vector_index_thread_pool_mutex_);

  DISALLOW_COPY_AND_ASSIGN(TSTabletManager);
};

// Helper to delete the transition-in-progress entry from the corresponding set
// when tablet bootstrap, create, and delete operations complete.
class TransitionInProgressDeleter : public RefCountedThreadSafe<TransitionInProgressDeleter> {
 public:
  TransitionInProgressDeleter(TransitionInProgressMap* map, std::mutex* mutex,
                              const TabletId& tablet_id);

 private:
  friend class RefCountedThreadSafe<TransitionInProgressDeleter>;
  ~TransitionInProgressDeleter();

  TransitionInProgressMap* const in_progress_;
  std::mutex* const mutex_;
  const std::string tablet_id_;
};

// Print a log message using the given info and tombstone the specified tablet.
// If tombstoning the tablet fails, a FATAL error is logged, resulting in a crash.
// If ts_manager pointer is passed in, it will unregister from the directory assignment map.
void LogAndTombstone(const scoped_refptr<tablet::RaftGroupMetadata>& meta,
                     const std::string& msg,
                     const std::string& uuid,
                     const Status& s,
                     TSTabletManager* ts_manager = nullptr);

// Delete the tablet using the specified delete_type as the final metadata
// state. Deletes the on-disk data, as well as all WAL segments.
// If ts_manager pointer is passed in, it will unregister from the directory assignment map.
Status DeleteTabletData(const scoped_refptr<tablet::RaftGroupMetadata>& meta,
                        tablet::TabletDataState delete_type,
                        const std::string& uuid,
                        const yb::OpId& last_logged_opid,
                        TSTabletManager* ts_manager = nullptr,
                        FsManager* fs_manager = nullptr);

// Return Status::IllegalState if leader_term < last_logged_term.
// Helper function for use with remote bootstrap.
Status CheckLeaderTermNotLower(const TabletId& tablet_id,
                               const std::string& uuid,
                               int64_t leader_term,
                               int64_t last_logged_term);

// Helper function to replace a stale tablet found from earlier failed tries.
Status HandleReplacingStaleTablet(scoped_refptr<tablet::RaftGroupMetadata> meta,
                                  std::shared_ptr<tablet::TabletPeer> old_tablet_peer,
                                  const TabletId& tablet_id,
                                  const std::string& uuid,
                                  const int64_t& leader_term);

Status ShutdownAndTombstoneTabletPeerNotOk(
    const Status& status, const tablet::TabletPeerPtr& tablet_peer,
    const tablet::RaftGroupMetadataPtr& meta, const std::string& uuid, const char* msg,
    TSTabletManager* ts_tablet_manager = nullptr);

} // namespace tserver
} // namespace yb
