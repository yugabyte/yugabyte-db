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

#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/xrepl_types.h"

#include "yb/common/common_types.pb.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/pg_types.h"

#include "yb/gutil/ref_counted.h"

#include "yb/master/cdc_table_safe_time_tracker.h"
#include "yb/master/cdc_table_sys_catalog_pollers.h"
#include "yb/master/cdcsdk_manager_if.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"
#include "yb/master/sys_catalog_types.h"

#include "yb/util/enums.h"
#include "yb/util/metrics_fwd.h"
#include "yb/util/monotime.h"
#include "yb/util/status.h"

namespace yb::cdc {
class GetChangesResponsePB;
}  // namespace yb::cdc

namespace yb::rpc {
class RpcContext;
}  // namespace yb::rpc

namespace yb::xcluster {
class XClusterConsumerClusterMetrics;
}  // namespace yb::xcluster

namespace yb::master {

class CDCStreamInfo;
class CdcTablePolledTablesPB;

using CDCStreamInfoPtr = scoped_refptr<CDCStreamInfo>;

// How the last refresh of the registry entry of a database with replication slots went.
YB_DEFINE_ENUM(CdcTableDatabaseHealth,
    (kOk)
    // It failed. The tservers keep the last entry of this leader term, and the CDC safe time moves:
    // see CdcsdkManager::RefreshDatabase for why that is safe.
    (kStale)
    // None has worked in this leader term yet. The tservers keep the entry they have, and the
    // CDC safe time stays at the persisted one.
    (kUnloaded)
    // The CDC table is gone, or is not the one that the changes were written to. As above, with the
    // CDC safe time held: a walsender finds the table by its name, and could read another one.
    (kHeld));

struct CdcTableDatabaseStatus {
  CdcTableDatabaseHealth health = CdcTableDatabaseHealth::kOk;
  // Below: unset if kOk.
  Status error;
  MonoTime failing_since;
  int failures_in_a_row = 0;
};

// With TEST_cdcsdk_enable_cdc_table, the changes of a database with replication slots are written
// to its CDC table by pollers on the tservers. This class decides what they poll.
//
// A database has one internal stream and any number of replication slots (see
// SysCDCStreamEntryPB). The scope of a slot is the tables of the publication it is bound to, or
// every table if it is bound to none. The tables in the scope of at least one slot are polled,
// and the internal stream has at least those, with the retention barriers their pollers rely on.
//
// What has to hold, for every table and every time from which a slot can ask for its changes:
// - The table is in the internal stream, with its barriers, before that time. See
//   PrepareReplicationSlot, CatalogManager::AlterPublicationModifyTables and
//   CatalogManager::CDCSDKStreamTakesNewTable.
// - The tablets of the table are in the registry before the CDC safe time of the database gets
//   past that time: a reader takes the changes up to the CDC safe time to be complete. See
//   PrepareReplicationSlot and ProcessSysCatalogChanges.
// - A change is polled with the replica identity that its relation has in pg_class as of the
//   commit time of the change (CdcTablePolledTablePB::replica_identities). For that, a poller
//   does not ask for the changes that commit after the time that the catalog changes have been
//   applied up to (CdcTableCatalogSafeTimePB).
// - The tablets of a table keep their history while a replica identity that takes before images
//   can apply to a change that is yet to be polled. See SetHistoryRetention.
//
// A database that fails, or that waits for its tablets, must not hold up another. So each has a
// lock of its own (CdcTableLock), and is refreshed by itself (RefreshDatabase).
class CdcsdkManager : public CdcsdkManagerIf {
 private:
  struct DatabaseState;
  struct Database;

 public:
  // The lock of one database. It is held while its internal stream or the tables in it are changed:
  // by a pass of the CDC bg task over the database, by the CDC service when it has read a change to
  // the catalog, while a replication slot is created, and while a DDL adds tables to the stream.
  // Sys catalog reads and writes and RPCs to tablets are done under it, so it must not be taken
  // with CatalogManager::mutex_ or a catalog entity lock held. No thread takes the locks of two
  // databases.
  class CdcTableLock {
   public:
    // Locks nothing.
    CdcTableLock() = default;
    CdcTableLock(CdcTableLock&&) = default;
    CdcTableLock& operator=(CdcTableLock&& other) noexcept;

    bool owns_lock() const { return lock_.owns_lock(); }
    const NamespaceId& namespace_id() const { return namespace_id_; }

   private:
    friend class CdcsdkManager;

    // What the lock guards.
    DatabaseState& state() const;

    NamespaceId namespace_id_;
    std::shared_ptr<Database> database_;
    // Last, to be unlocked before the mutex can go.
    std::unique_lock<std::timed_mutex> lock_;
  };

  // What the master leader has for the databases that are polled into their CDC table, for its
  // /cdc-table page.
  struct CdcTableStatus {
    struct Slot {
      std::string slot_id;
      std::string slot_name;
      // Empty if the slot is bound to no publication.
      std::string publication_name;
      bool takes_new_tables = false;
      // kMin while the slot is being created.
      HybridTime start_time;
    };

    struct PolledTable {
      TableId table_id;
      // Empty if the master no longer has the table.
      std::string table_name;
      // Invalid if not set, see CdcTablePolledTablePB.
      HybridTime start_time;
      HybridTime stop_time;
      // Those of its tablets that are in the registry.
      size_t num_tablets = 0;
    };

    struct Stream {
      NamespaceId namespace_id;
      // Empty if the database is gone.
      NamespaceName namespace_name;
      std::string stream_id;
      // Without an entry in the registry no tserver polls for the stream, and its CDC table and
      // tablets are not known here.
      bool in_registry = false;
      TableId cdc_table_id;
      // Not counting the sys catalog tablet.
      size_t num_polled_tablets = 0;
      bool poll_sys_catalog = false;
      // The tserver that polls the sys catalog tablet for the stream. Empty if none is picked.
      std::string sys_catalog_poller_ts_uuid;
      std::vector<Slot> slots;
      std::vector<PolledTable> polled_tables;
      // nullopt while the database has none.
      std::optional<HybridTime> cdc_safe_time;
      std::optional<HybridTime> catalog_safe_time;
    };

    // TEST_cdcsdk_enable_cdc_table.
    bool enabled = false;
    // Whether the registry has been started in the current leader term. Until then the registry
    // version is not set, and no stream is in the registry.
    bool registry_computed = false;
    uint64_t registry_version = 0;
    // The internal streams that are polled, in the order of their ids. Every database has an
    // internal stream, and only those with replication slots are polled.
    std::vector<Stream> streams;
  };

  explicit CdcsdkManager(
      Master& master, CatalogManager& catalog_manager, SysCatalogTable& sys_catalog);

  ~CdcsdkManager() override;

  void RunBgTasks(const LeaderEpoch& epoch) override;

  // Computes and persists the CDC safe times, and moves the pollers of the sys catalog tablet that
  // are stuck. On a task of its own, and without the lock of any database, since a refresh of a
  // database can wait for its tablets for long.
  void RunSafeTimeTask(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // Adds the CDC table poller registry if the tserver has not applied the current version, and
  // takes the tserver's reports of split tablets.
  void FillHeartbeatResponse(const TSHeartbeatRequestPB& req, TSHeartbeatResponsePB* resp)
      EXCLUDES(cdc_table_registry_mutex_);

  // Fails in a leader term that has no registry yet: an older one, or none, must not pass for the
  // tablets that are polled now. The databases that are yet to be refreshed in this term are
  // in unloaded_stream_ids.
  Result<cdc::CdcTablePollerRegistryPB> GetCdcTableRegistry() const
      EXCLUDES(cdc_table_registry_mutex_);

  // By database, the CDC safe times that the heartbeat responses carry.
  std::unordered_map<NamespaceId, HybridTime> GetCdcSafeTimes() const
      EXCLUDES(cdc_table_registry_mutex_);

  // The databases whose changes are polled, and those that failed to be.
  std::unordered_map<NamespaceId, CdcTableDatabaseStatus> GetCdcTableDatabaseStatuses() const
      EXCLUDES(cdc_table_registry_mutex_);

  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> TEST_CdcTableCoveredTablets() const
      EXCLUDES(cdc_table_registry_mutex_);

  // For the /cdc-table page. Takes the lock of no database, which a pass of the CDC bg task holds
  // across RPCs: what is polled is taken from the registry and from what is persisted with the
  // streams.
  CdcTableStatus GetCdcTableStatus() const EXCLUDES(cdc_table_registry_mutex_);

  // The CDC safe time gauges of the database, or nullptr if it has none.
  xcluster::XClusterConsumerClusterMetrics* TEST_GetCdcSafeTimeMetrics(
      const NamespaceId& namespace_id) const EXCLUDES(cdc_table_registry_mutex_);

  // A master that is not the leader computes no CDC safe time, so it has no gauges of one.
  void ClearCdcSafeTimeMetrics() EXCLUDES(cdc_table_registry_mutex_);

  // Called by the CDC service of the master with the changes of the sys catalog tablet that it is
  // about to return to the poller of an internal stream. Applies the changes to the catalog of
  // the database to the tables that are polled, each as of its own commit time and in commit
  // order, and brings the registry in line.
  //
  // This has to be done before the response is sent. The poller of the sys catalog tablet moves
  // its safe time past the commit time of such a change only once it has the response, and the
  // CDC safe time of the database must not get past that commit time before the tablets of a table
  // that the change brought into a scope are in the registry.
  Status ProcessSysCatalogChanges(
      const xrepl::StreamId& stream_id, const cdc::GetChangesResponsePB& resp,
      CoarseTimePoint deadline) EXCLUDES(cdc_table_registry_mutex_);

  // Called by the CDC service of the master when the tserver asks for changes of the sys catalog
  // tablet for an internal stream. See CdcTableSysCatalogPollers.
  void SysCatalogPolled(const xrepl::StreamId& stream_id, const std::string& ts_uuid)
      EXCLUDES(cdc_table_registry_mutex_);

  // A table that was dropped or rewritten, and a tablet that was split, are kept hidden for a
  // CDCSDK stream until the restart time of its slot is past the time they were hidden at. An
  // internal stream has no slot. This is the time that decides in its place: the CDC safe time of
  // the database once the table is no longer polled, and the minimum time until then. Returns
  // nullopt for any other stream.
  //
  // Neither condition is enough by itself:
  // - While the table is polled, its pollers still read its tablets.
  // - A table that is not polled can be one that entered a scope and was dropped by changes to the
  //   catalog that the master has not been served yet, see ProcessSysCatalogChanges. The CDC safe
  //   time cannot get past the commit time of a change before the master has applied it. So once
  //   it is past the hide time, the table has been polled for every time that it was in a scope,
  //   given that a table is only hidden after the changes that brought it into one have committed.
  std::optional<HybridTime> GetTimeDoneWithHiddenTable(
      const CDCStreamInfo& stream, const TableId& table_id) const;

  // Called while a replication slot is created in a database with a CDC table, before the record
  // of the slot exists. scope_table_ids are the tables in the scope of the slot, or nullopt if
  // every table is.
  //
  // Makes the internal stream of the database have those tables, and has them polled. The lock
  // that is returned has to be held until the record of the slot exists or its creation has
  // failed: nothing else gets to decide that no slot needs these tables in between.
  Result<CdcTableLock> PrepareReplicationSlot(
      const NamespaceId& namespace_id, const std::optional<std::vector<TableId>>& scope_table_ids,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  // To be called once the record of the slot exists, with 'lock' the one PrepareReplicationSlot
  // returned. Does what the next pass of the CDC bg task would do for the new slot, so that the
  // creation of a slot returns with everything in place.
  Status ReplicationSlotCreated(const CdcTableLock& lock, const LeaderEpoch& epoch);

  // Also for whoever adds tables to an internal stream from outside this class. Returns TimedOut if
  // the lock is not free by the deadline. Not locked if no changes are written to CDC tables.
  Result<CdcTableLock> LockDatabase(
      const NamespaceId& namespace_id, CoarseTimePoint deadline, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_databases_mutex_);

  // Adds tables to an internal stream, with their rows in cdc_state and their retention barriers.
  // Their history is kept from here on if the replica identity in their DocDB schema takes before
  // images. That is the one of an ALTER TABLE that is yet to commit, if there is one, which
  // pg_class does not show. 'lock' is the one of the database of the stream.
  Status AddTablesToInternalStream(
      const CdcTableLock& lock, const CDCStreamInfoPtr& stream,
      const std::vector<TableId>& table_ids, rpc::RpcContext* rpc, const LeaderEpoch& epoch,
      UseAlterTableThrottler use_throttler);

  // Called while an ALTER TABLE ... REPLICA IDENTITY is run, once the DocDB schema of the table
  // has the new replica identity and before the statement can commit. If the new one takes before
  // images and the table is in the internal stream of its database, or is about to be taken into
  // it, its tablets are told to keep their history from here on.
  //
  // Nothing is done for one that takes none: the changes from before the statement commits are
  // still polled with the old one. The history is given up by ReconcileHistoryRetention.
  Status ReplicaIdentityAltered(
      const TableInfoPtr& table, PgReplicaIdentity replica_identity, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // Called when the master is done with a DDL that adds tables to a publication of the database,
  // whether the DDL committed or not.
  void PublicationDdlFinished(const NamespaceId& namespace_id)
      EXCLUDES(publication_ddl_times_mutex_);

  // Invalidates a replication slot of the database, or every one without slot_id. An invalidated
  // slot can no longer be read or acknowledged, only dropped, and once no walsender can read for
  // it (see FenceInvalidatedSlots) its changes are no longer kept. 'reason' goes into the errors
  // that the users of the slot get, and completes "invalidated: ".
  //
  // The slots are marked one at a time. After a failure or a master failover the call can be
  // repeated: a slot that is marked keeps its first time and reason. Fails until every node runs a
  // version that knows of invalidated slots, and with TimedOut as LockDatabase does.
  Status InvalidateSlots(
      const NamespaceId& namespace_id, const std::optional<xrepl::StreamId>& slot_id,
      const std::string& reason, CoarseTimePoint deadline, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_databases_mutex_, cdc_table_registry_mutex_);

 private:
  // The positions that the pollers of the split tablets of a stream reported, by tablet.
  using CdcTableSplitReports = std::map<TabletId, cdc::CdcTablePollerPositionPB>;

  // The tablets polled for a stream.
  struct CdcTablePolledTablets {
    struct Tablet {
      // The polled tables that the tablet holds. More than one for a colocated tablet.
      std::set<TableId> table_ids;
      // Where its poller starts, if not from the tablet's own row in cdc_state alone: see
      // CdcTableTabletStartPB.
      std::optional<cdc::CdcTablePollerPositionPB> start_position;
    };

    bool initialized = false;
    std::map<TabletId, Tablet> tablets;
    // The polled tables whose tablets have been added to 'tablets'.
    std::set<TableId> tables;
  };

  // A replication slot, for what it brings into the tables that are polled.
  struct SlotScope {
    xrepl::StreamId slot_id;
    // Empty if the slot is bound to no publication: every table is in its scope.
    std::string publication_name;
    // Whether every table is in its scope, so that a table that is created is as well: the slot
    // is bound to no publication, or to one that is FOR ALL TABLES, which a publication cannot
    // stop being.
    bool takes_new_tables;
    // The time the slot starts from. kMin while it is being created.
    HybridTime start_time;
    std::string slot_name;
  };

  using PgClassByReadTime = std::map<HybridTime, PgOidToRelfilenodeAndReplidentMap>;

  struct DatabaseMetrics;

  // An invalidated slot that the tservers are told of.
  struct InvalidatedSlot {
    NamespaceId namespace_id;
    std::string reason;
    // No heartbeat of this leader term was answered without the slot after this.
    MonoTime announced_at;
  };

  // What this class keeps for a database in the current leader term, on top of what is persisted
  // with its internal stream.
  struct DatabaseState {
    int64_t leader_term = -1;
    // The internal stream that the rest is about.
    xrepl::StreamId stream_id = xrepl::StreamId::Nil();
    // The slots that the polled tables were last brought in line with.
    std::optional<std::set<xrepl::StreamId>> slot_ids;
    // The tables of the stream that were found to be in no scope, with the time they were found
    // so at. See ReleaseUnneededTables.
    std::map<TableId, HybridTime> release_candidates;
    // The tables whose history was found to be kept for nothing. See ReconcileHistoryRetention.
    struct HistoryReleaseCandidate {
      // An upper bound of the commit time of every DDL on the table that was done with by then.
      HybridTime time;
      // The time of the decision that the history is kept by. A later one starts this over.
      uint64_t decision_time;
    };
    std::map<TableId, HistoryReleaseCandidate> history_release_candidates;
    // Not persisted, and not derived from the tables' current tablets on every pass: a split tablet
    // stays polled until the CDC service tells its poller about the split, which is when its
    // children can take over. A new master leader starts from the current tablets of the polled
    // tables, which are persisted with the stream. See UpdateCdcTablePolledTablets.
    CdcTablePolledTablets polled_tablets;
    // The garbage collection bound last sent, and the CDC table it was sent to. See
    // SendCdcTableGcBound.
    TableId gc_bound_table_id;
    HybridTime gc_bound_sent;
    CoarseTimePoint gc_bound_sent_at;
    // The slot that holds the restart time of the stream.
    xrepl::StreamId slowest_slot_id = xrepl::StreamId::Nil();
    // The slots that are past cdc_table_max_slot_retention_secs, with when this leader first found
    // them so. See InvalidateSlotsFarBehind.
    std::map<xrepl::StreamId, MonoTime> slots_far_behind;
    // See GetDatabaseMetrics.
    std::shared_ptr<DatabaseMetrics> metrics;

    // Below: only while the database has no slots. The CDC table that gets the garbage collection
    // bound, found by its name.
    TableId unpolled_cdc_table_id;
    // Whether the stream has had no slot entry in cdc_state since it was last deactivated.
    bool slot_entry_deleted = false;
  };

  struct Database {
    std::timed_mutex mutex;
    // Guarded by mutex. Only reached through a CdcTableLock.
    DatabaseState state;
  };

  // The last refresh of a registry entry, if it failed.
  struct RefreshFailure {
    NamespaceId namespace_id;
    Status error;
    MonoTime since;
    int failures_in_a_row = 0;
    // See CdcTableDatabaseHealth::kHeld.
    bool cdc_table_is_wrong = false;
  };

  // nullopt if the lock is not free.
  std::optional<CdcTableLock> TryLockDatabase(
      const NamespaceId& namespace_id, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_databases_mutex_);

  std::shared_ptr<Database> GetDatabase(const NamespaceId& namespace_id)
      EXCLUDES(cdc_table_databases_mutex_);

  // Starts the state over if it is from an earlier leader term.
  static CdcTableLock MakeLock(
      const NamespaceId& namespace_id, std::shared_ptr<Database> database,
      std::unique_lock<std::timed_mutex> lock, const LeaderEpoch& epoch);

  // The internal stream of the locked database, or nullptr. Starts the state over if it is about
  // another one.
  CDCStreamInfoPtr FindInternalStream(const CdcTableLock& lock);

  // A pass of the CDC bg task: refreshes every database that is not locked by another thread. One
  // that is locked, or that fails, is left to the next pass.
  void RefreshCdcTableRegistry(const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_databases_mutex_, cdc_table_registry_mutex_);

  // Starts the registry of this leader term, if that is yet to be done: without the entry of any
  // database, and with the persisted CDC safe times and the invalidated slots. Every other change
  // to the registry comes after it.
  void StartCdcTableRegistry(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // Brings the registry entry of the locked database up to date and publishes it, and then brings
  // the rest in line with its slots. With slot_is_being_created, a slot is being created that is
  // not among the slots yet, and only the first part is done.
  //
  // Returns whether the first part worked. If it did not, the entry stays what it was. No change
  // below the CDC safe time is missed for that:
  // - A table that enters a scope holds the safe time of the sys catalog poller below that time
  //   until its tablets are in the entry, see ProcessSysCatalogChanges.
  // - The creation of a slot fails.
  // - A tablet that was split stays in the entry, and its safe time does not get past the split.
  // - A table that left its last scope stays polled, which can only hold the CDC safe time back.
  // A failure of the second part is logged, and the next pass tries again.
  Status RefreshDatabase(
      const CdcTableLock& lock, bool slot_is_being_created, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // The first part of RefreshDatabase. It goes by what is persisted with the stream, without reads
  // of the catalog as of an earlier time and without RPCs to tablets, so that little can fail it.
  Status RefreshRegistryEntry(
      const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);
  Status DoRefreshRegistryEntry(
      const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch,
      bool* cdc_table_is_wrong) EXCLUDES(cdc_table_registry_mutex_);

  // Brings the polled tables in line with the slots of the database. Returns whether they changed.
  Result<bool> ReconcilePolledTables(
      const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, DatabaseState& state,
      const LeaderEpoch& epoch);

  // The rest of RefreshDatabase: the slot entry of the stream, the garbage collection bound of the
  // CDC table, the slots that are too far behind, and the tables and the history that are no longer
  // needed.
  //
  // The bound is a time that no slot of the database reads a change from before, now or later:
  // - With slots, the restart time of the stream's slot entry. A slot's restart time never moves
  //   back, and that of the stream never does either: the stream holds the lowest of its slots',
  //   and a slot that is created starts after it.
  // - Without slots, cdc_table_gc_time of the stream, see DeactivateInternalStream. The first slot
  //   that is created later starts after it, see ActivateInternalStream.
  Status MaintainInternalStream(
      const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, DatabaseState& state,
      const LeaderEpoch& epoch);

  // Sends the garbage collection bound of a database without slots, if it has one.
  void SendCdcTableGcBoundWithoutSlots(
      const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch);

  // Sends the tablets of the CDC table of the database its bound when it has risen by
  // cdc_table_gc_interval_ms since it was last sent in this leader term, or when that was
  // kCdcTableGcResendInterval ago.
  void SendCdcTableGcBound(
      const TableId& cdc_table_id, HybridTime gc_time, DatabaseState& state,
      const LeaderEpoch& epoch);

  // The part of InvalidateSlots for the locked database.
  Status DoInvalidateSlots(
      const NamespaceId& namespace_id, const std::optional<xrepl::StreamId>& slot_id,
      const std::string& reason, DatabaseState& state, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // Counts out the invalidated slots of the locked database that no walsender can read for any
  // more.
  //
  // A tserver answers a walsender's check of its slot only within half of the fence that the last
  // heartbeat response with a CdcTableSlotInvalidationPB brought, from when it sent that request.
  // If the response is from before the slot was announced, so is the request, and the checks end
  // before announced_at plus the fence. The time is counted from the start of the registry of a new
  // leader again: an earlier one can have failed before it told the tservers.
  Status FenceInvalidatedSlots(const NamespaceId& namespace_id, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // Invalidates the slots of the stream's database that have had a change to read for longer than
  // cdc_table_max_slot_retention_secs. A slot that has read everything is not behind, however old
  // its restart time is.
  Status InvalidateSlotsFarBehind(
      const CDCStreamInfoPtr& stream, const TableId& cdc_table_id,
      const std::vector<SlotScope>& slots, DatabaseState& state, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // The invalidated slots of every database, without announced_at.
  std::map<xrepl::StreamId, InvalidatedSlot> GetInvalidatedSlots() const;

  // Stops telling the tservers of the invalidated slots that are gone.
  void ForgetDroppedInvalidatedSlots() EXCLUDES(cdc_table_registry_mutex_);

  // Adds the invalidated slots and what the tservers look for the oldest unread changes with.
  void FillSlotInvalidation(CdcTableSlotInvalidationPB* invalidation)
      REQUIRES(cdc_table_registry_mutex_);

  DatabaseMetrics& GetDatabaseMetrics(const NamespaceId& namespace_id, DatabaseState& state);

  // Puts the entry in the registry in place of the one of the same stream.
  void PublishRegistryEntry(cdc::CdcTableStreamEntryPB entry, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // The stream is no longer polled.
  void RemoveRegistryEntry(const xrepl::StreamId& stream_id, const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_registry_mutex_);

  // Records how RefreshRegistryEntry went for a stream that is polled.
  void RecordRefreshResult(
      const CDCStreamInfo& stream, const Status& status, bool cdc_table_is_wrong,
      const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // The entry of the stream in the registry, or nullptr.
  const cdc::CdcTableStreamEntryPB* FindRegistryEntryUnlocked(
      const xrepl::StreamId& stream_id) const REQUIRES(cdc_table_registry_mutex_);

  // To be called after a change to the registry: gives it a new version.
  void RegistryChangedUnlocked(int64_t leader_term) REQUIRES(cdc_table_registry_mutex_);

  // Has another tserver poll the sys catalog tablet for each stream whose poller should move, see
  // CdcTableSysCatalogPollers. Not for a database that is held: nothing waits on its poller.
  void MoveSysCatalogPollers(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // The version of a new non-empty registry, see cdc_table_registry_last_version_.
  uint64_t NextCdcTableRegistryVersion(int64_t leader_term)
      REQUIRES(cdc_table_registry_mutex_);

  // Brings the polled tablets of a stream up to date:
  // - adds the tablets of the tables that are polled now and were not before,
  // - removes the tablets of the tables that are no longer polled,
  // - replaces each tablet whose poller reported a split with both its children.
  Status UpdateCdcTablePolledTablets(
      const xrepl::StreamId& stream_id, const CdcTablePolledTablesPB& polled_tables,
      const CdcTableSplitReports& split_reports, CdcTablePolledTablets* polled);

  // The CDC table of the database of the stream, by its name. Goes through every table, so it is
  // done for the first slot only: see SysCDCStreamEntryPB::cdc_table_id.
  Result<TableId> FindCdcTableId(const CDCStreamInfo& stream);

  // Whether the table with this id is still the one that a walsender finds by the name of the CDC
  // table.
  Status CheckCdcTable(const TableId& cdc_table_id);

  // Below, a function that takes an internal stream and changes it, or that takes a DatabaseState,
  // is called with the lock of the database held.

  // In the order of their ids, so that every pass takes them in the same order.
  std::vector<CDCStreamInfoPtr> GetInternalStreams() const;

  // The slots of the database that are not being dropped and that the CDC table is kept for: an
  // invalidated one is among them until FenceInvalidatedSlots counts it out.
  std::vector<SlotScope> GetSlots(const NamespaceId& namespace_id) const;

  // The first slot of a database: the stream gets the catalog tables with its barrier on the sys
  // catalog tablet, and is polled from here on.
  Status ActivateInternalStream(
      const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch);

  // No slot is left: nothing of the stream is polled, and it gives up its tables and its slot
  // entry. Before the slot entry goes, cdc_table_gc_time of the stream is raised to now: from then
  // on, no slot of the database reads a change that committed before it.
  Status DeactivateInternalStream(
      const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch);

  // Keeps cdcsdk_ysql_include_new_tables of the stream true while the scope of some slot is every
  // table, so that a table gets its barriers when its tablets are created.
  Status SetIncludeNewTables(
      const CDCStreamInfoPtr& stream, bool include_new_tables, const LeaderEpoch& epoch);

  // Makes the stream have the tables that it does not have yet, with their retention barriers.
  // A table that enters a scope is expected to be in the stream by then, see the class comment.
  // With 'expected_in_stream', one that is not is reported: the changes that it got before its
  // barriers were set here are lost.
  Status EnsureTablesInInternalStream(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids,
      bool expected_in_stream, rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  // Takes out of the stream the tables that are in no scope, and whose changes up to the time
  // they left their last scope are in the CDC table.
  Status ReleaseUnneededTables(
      const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots,
      const CdcTablePolledTablesPB& polled_tables, DatabaseState& state, const LeaderEpoch& epoch);

  // The tables that are in the scope of at least one of the slots, going by the catalog of the
  // database as of the given time. A slot that starts after that time is taken as of the time it
  // starts from: the tables in its scope then are polled for it, whatever the catalog had before.
  //
  // pg_class is read through 'pg_class' if given, see ReadPgClass.
  Result<std::set<TableId>> ReadTablesInScope(
      const CDCStreamInfo& stream, const std::vector<SlotScope>& slots, HybridTime time,
      PgClassByReadTime* pg_class = nullptr);

  // pg_class of the database as of read_ht. Read once per time for the calls that share
  // 'pg_class'.
  Result<const PgOidToRelfilenodeAndReplidentMap*> ReadPgClass(
      PgOid database_oid, HybridTime read_ht, PgClassByReadTime* pg_class);

  // The PG relation that the table stores, or nullopt if the table is gone. A relation that is
  // rewritten keeps its oid and gets another table.
  std::optional<PgOid> RelationOid(const TableId& table_id) const;

  // The split tablets that the tablet descends from and that still exist, nearest first. See
  // CdcTableTabletStartPB for what a poller of the tablet does with them.
  std::vector<TabletId> SplitAncestors(const TabletId& tablet_id) const;

  // Makes the tables of polled_tables what they have to be as of the given time, which is the
  // commit time of a change to the catalog of the database, or the time the catalog was last
  // applied up to when the slots have changed. Returns whether they changed.
  Result<bool> UpdatePolledTablesAsOf(
      const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, HybridTime time,
      const LeaderEpoch& epoch, CdcTablePolledTablesPB* polled_tables);

  // The part of ProcessSysCatalogChanges for a response with changes to the catalog that the
  // tables in scope follow from, which committed at commit_times.
  Status ApplyCatalogChanges(
      const CDCStreamInfoPtr& stream, const std::set<uint64_t>& commit_times,
      CoarseTimePoint deadline, const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // The entry of cdc_table_catalog_safe_times_ for the stream, or kMin if it has none in this
  // leader term.
  HybridTime CatalogSafeTime(const xrepl::StreamId& stream_id, const LeaderEpoch& epoch) const
      EXCLUDES(cdc_table_registry_mutex_);

  // The CDC safe time of the database of the internal stream, or nullopt while it has none in
  // this leader term.
  std::optional<HybridTime> CdcSafeTime(const xrepl::StreamId& stream_id) const
      EXCLUDES(cdc_table_registry_mutex_);

  // Drops the reports of the tservers that are no longer alive, computes the CDC safe times, and
  // has them sent to the tservers once every live tserver has reported in this leader term.
  void ComputeCdcSafeTimes(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // Computes the CDC safe times from the reports of the tservers, see CdcTableSafeTimeTracker.
  // Also run by the heartbeats, which bring the reports.
  void UpdateCdcSafeTimesUnlocked(int64_t leader_term) REQUIRES(cdc_table_registry_mutex_);

  // Sets cdc_consumer_safe_time_lag and cdc_consumer_safe_time_skew of each polled database. The
  // skew is taken to the highest safe time that a tserver reports for the stream, which is the
  // minimum over that tserver's pollers: it shows a tserver that is behind, not a single tablet.
  void UpdateCdcSafeTimeMetricsUnlocked() REQUIRES(cdc_table_registry_mutex_);

  // Every cdc_table_safe_time_persist_interval_secs.
  void PersistCdcSafeTimes(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // Removes the tables that are in no scope any more, once the CDC table has their changes up to
  // the time they left the last one. Returns whether polled_tables changed.
  bool RemoveStoppedTables(const CDCStreamInfo& stream, CdcTablePolledTablesPB* polled_tables);

  Status PersistPolledTables(
      const CDCStreamInfoPtr& stream, const CdcTablePolledTablesPB& polled_tables,
      const LeaderEpoch& epoch, const std::optional<TableId>& cdc_table_id = std::nullopt);

  Status DoAddTablesToInternalStream(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch, UseAlterTableThrottler use_throttler);

  // Gives each polled table the replica identity that its relation has in pg_class as of the
  // given time: the first one of a table that has none yet, and another one from that time on
  // for a table whose last one differs. Returns whether polled_tables changed.
  //
  // With only_tables_without_any, the tables that have one are left as they are. That is for a
  // time that is not the commit time of a change to the catalog, such as now: a table that was
  // polled before has its replica identities as of the time that the catalog changes have been
  // applied up to, and a change since is yet to be applied, as of its own commit time.
  Result<bool> UpdateReplicaIdentitiesAsOf(
      const CDCStreamInfo& stream, HybridTime time, CdcTablePolledTablesPB* polled_tables,
      bool only_tables_without_any = false, PgClassByReadTime* pg_class = nullptr);

  // Persists, with the stream, a decision on the history of tables that is about to be sent to
  // their tablets, and returns its time. Persisted first, and the time with it: a tablet goes by
  // the decision with the latest time, so a new master leader must not hand out an earlier one,
  // and has to know of every table that may have been told to keep its history.
  // - requiring_table_ids are told to keep it.
  // - releasing_table_ids are told not to.
  // Either way FinishHistoryDecision is called once all the tablets have been told. A master
  // leader that finds a decision that was not finished sends it again, see
  // ReconcileHistoryRetention.
  Result<HybridTime> PersistHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& requiring_table_ids,
      const std::vector<TableId>& releasing_table_ids, const LeaderEpoch& epoch);

  // For a decision that tells all of table_ids the same.
  Result<HybridTime> PersistHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      const LeaderEpoch& epoch);
  Status FinishHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      const LeaderEpoch& epoch);

  // The tablets of required_table_ids have been told to keep their history. Those of
  // removed_table_ids have been told not to, or have nothing to be told any more.
  Status FinishHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& required_table_ids,
      const std::vector<TableId>& removed_table_ids, const LeaderEpoch& epoch);

  // Tells the tablets of tables that have their rows in cdc_state whether to keep their history,
  // and waits for all of them. A tablet then keeps its history from the time it is told, which
  // is why this is done before the replica identity that needs it can commit.
  Status SetHistoryRetention(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  // The lowest of the safe times in the rows in cdc_state of the polled tablets of the table: a
  // poller that starts on one of them asks for the changes that commit after the time in its
  // row. nullopt if that is not known for all of them.
  Result<std::optional<HybridTime>> MinPolledSafeTime(
      const xrepl::StreamId& stream_id, const TableId& table_id,
      const CdcTablePolledTablets& polled);

  // Brings what the tablets keep their history for in line with the replica identities of the
  // polled tables:
  // - Drops a replica identity of a table once no poller can ask for a change it applies to.
  // - Has the history of a table given up once none of its replica identities takes before
  //   images, no DDL on the table is in flight, and every DDL that was has been applied to the
  //   polled tables. That covers an ALTER TABLE to a replica identity that takes none, once the
  //   changes from before it are polled, and one to a replica identity that takes them which
  //   rolled back.
  // - Has the history of a table kept if one of its replica identities takes before images and
  //   nothing has asked for it, which is too late for the changes since.
  Status ReconcileHistoryRetention(
      const CDCStreamInfoPtr& stream, CdcTablePolledTablesPB* polled_tables, DatabaseState& state,
      const LeaderEpoch& epoch);

  Master& master_;
  CatalogManager& catalog_manager_;
  SysCatalogTable& sys_catalog_;

  std::mutex cdc_table_databases_mutex_;
  // Every one that was locked and still exists.
  std::unordered_map<NamespaceId, std::shared_ptr<Database>> cdc_table_databases_
      GUARDED_BY(cdc_table_databases_mutex_);

  // By database, a time that the changes to the catalog of every DDL that added tables to a
  // publication and that the master is done with committed before, if they committed. Only what
  // this master leader has seen: see ReleaseUnneededTables for why that is enough.
  std::mutex publication_ddl_times_mutex_;
  std::unordered_map<NamespaceId, HybridTime> last_publication_ddl_times_
      GUARDED_BY(publication_ddl_times_mutex_);

  // Taken after the lock of a database, if both are.
  mutable std::mutex cdc_table_registry_mutex_;
  // Not persisted: a new master leader recomputes it, one database at a time.
  // TODO: send each tserver only the entries relevant to it instead of the full registry.
  cdc::CdcTablePollerRegistryPB cdc_table_registry_ GUARDED_BY(cdc_table_registry_mutex_);
  // The version of the last non-empty registry that this master computed: its leader term in the
  // high 32 bits and a count in the low ones. The master and the tservers only compare versions for
  // equality, so a new registry must not reuse a version that some tserver may still hold, from an
  // earlier leader or from earlier in this term: that tserver would keep polling its old tablets.
  // Raft gives a term one leader, and the count only grows within a term. A wall clock version
  // could repeat after the clock steps back.
  uint64_t cdc_table_registry_last_version_ GUARDED_BY(cdc_table_registry_mutex_) = 0;
  // The leader term that cdc_table_registry_ is from, see StartCdcTableRegistry.
  std::optional<int64_t> cdc_table_registry_leader_term_ GUARDED_BY(cdc_table_registry_mutex_);
  // The internal streams that are polled, with their databases: those with an entry in the
  // registry, and its unloaded_stream_ids.
  std::map<xrepl::StreamId, NamespaceId> cdc_table_polled_streams_
      GUARDED_BY(cdc_table_registry_mutex_);
  // The databases whose last refresh failed, by internal stream.
  std::unordered_map<xrepl::StreamId, RefreshFailure> cdc_table_refresh_failures_
      GUARDED_BY(cdc_table_registry_mutex_);
  // By stream, from the heartbeats since the last refresh of its database. The tservers repeat
  // their reports, so nothing is lost by dropping the ones that a refresh could not use.
  std::unordered_map<xrepl::StreamId, CdcTableSplitReports> cdc_table_split_reports_
      GUARDED_BY(cdc_table_registry_mutex_);
  // By internal stream, the time that the catalog changes of its database have been applied to
  // the polled tables and to cdc_table_registry_ up to, in the leader term of the registry. Set
  // after the registry has them, from the safe times of the responses that
  // ProcessSysCatalogChanges was called with. Not under the lock of the database: see there.
  std::unordered_map<xrepl::StreamId, HybridTime> cdc_table_catalog_safe_times_
      GUARDED_BY(cdc_table_registry_mutex_);
  CdcTableSysCatalogPollers cdc_table_sys_catalog_pollers_ GUARDED_BY(cdc_table_registry_mutex_);
  // Of the leader term of the registry.
  std::map<xrepl::StreamId, InvalidatedSlot> cdc_table_invalidated_slots_
      GUARDED_BY(cdc_table_registry_mutex_);
  // The longest fence that a tserver can still go by. Not cdc_table_slot_invalidation_fence_ms,
  // which can be lowered at any time.
  MonoDelta cdc_table_max_fence_sent_ GUARDED_BY(cdc_table_registry_mutex_) = MonoDelta::kZero;
  // By internal stream that is polled, the CDC table of its database and its restart time.
  std::unordered_map<xrepl::StreamId, std::pair<TableId, HybridTime>> cdc_table_restart_times_
      GUARDED_BY(cdc_table_registry_mutex_);
  // By tserver UUID, the last TSHeartbeatRequestPB.cdc_table_oldest_unread_times. An old one does
  // no harm: a slot that has read past the time in it does not match it.
  std::unordered_map<std::string, std::unordered_map<TableId, HybridTime>>
      cdc_table_oldest_unread_times_ GUARDED_BY(cdc_table_registry_mutex_);
  CdcTableSafeTimeTracker cdc_table_safe_time_tracker_ GUARDED_BY(cdc_table_registry_mutex_);
  // The leader term of the heartbeats that cdc_table_safe_time_tracker_ has the reports of.
  std::optional<int64_t> cdc_table_safe_time_tracker_leader_term_
      GUARDED_BY(cdc_table_registry_mutex_);
  // By internal stream that is polled, the CDC safe time of its database. Starts from the
  // persisted times in each leader term, and only moves forward in it.
  std::unordered_map<xrepl::StreamId, HybridTime> cdc_safe_times_
      GUARDED_BY(cdc_table_registry_mutex_);
  MonoTime cdc_safe_times_computed_at_ GUARDED_BY(cdc_table_registry_mutex_);
  // The leader term in which the tservers get cdc_safe_times_. Not before every live tserver has
  // reported the CDC safe times it hands out, which cdc_safe_times_ are then raised to: a tserver
  // that restarted gets none lower than it handed out before, as long as another one has it.
  std::optional<int64_t> cdc_safe_times_sent_leader_term_ GUARDED_BY(cdc_table_registry_mutex_);
  // Only used by RunSafeTimeTask.
  MonoTime cdc_safe_times_persisted_at_;
  // By database that is polled, in the leader term of the registry.
  std::unordered_map<NamespaceId, std::unique_ptr<xcluster::XClusterConsumerClusterMetrics>>
      cdc_safe_time_metrics_ GUARDED_BY(cdc_table_registry_mutex_);

  scoped_refptr<Counter> metric_refresh_failures_;
};

}  // namespace yb::master
