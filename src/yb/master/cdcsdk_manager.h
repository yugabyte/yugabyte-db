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
#include "yb/master/cdcsdk_manager_if.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"
#include "yb/master/sys_catalog_types.h"

#include "yb/util/monotime.h"
#include "yb/util/status_fwd.h"

namespace yb::cdc {
class GetChangesResponsePB;
}  // namespace yb::cdc

namespace yb::rpc {
class RpcContext;
}  // namespace yb::rpc

namespace yb::master {

class CDCStreamInfo;
class CdcTablePolledTablesPB;

using CDCStreamInfoPtr = scoped_refptr<CDCStreamInfo>;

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
class CdcsdkManager : public CdcsdkManagerIf {
 public:
  // Of cdc_table_mutex_. The functions that return or take one are NO_THREAD_SAFETY_ANALYSIS: the
  // analysis can't follow a lock that is handed to the caller. Those that take one check it at run
  // time, see HoldsInternalStreamsLock.
  using CdcTableLock = std::unique_lock<std::mutex>;
  // By CDC table, the time that no replication slot of its database reads a change from before.
  using CdcTableGcBounds = std::unordered_map<TableId, HybridTime>;

  explicit CdcsdkManager(
      Master& master, CatalogManager& catalog_manager, SysCatalogTable& sys_catalog);

  ~CdcsdkManager() override;

  void RunBgTasks(const LeaderEpoch& epoch) override;

  // Adds the CDC table poller registry if the tserver has not applied the current version, and
  // takes the tserver's reports of split tablets.
  void FillHeartbeatResponse(const TSHeartbeatRequestPB& req, TSHeartbeatResponsePB* resp)
      EXCLUDES(cdc_table_registry_mutex_);

  // Fails until the registry has been computed in the current leader term: an older one, or none,
  // must not pass for the tablets that are polled now.
  Result<cdc::CdcTablePollerRegistryPB> GetCdcTableRegistry() const
      EXCLUDES(cdc_table_registry_mutex_);

  // By database, the CDC safe times that the heartbeat responses carry.
  std::unordered_map<NamespaceId, HybridTime> GetCdcSafeTimes() const
      EXCLUDES(cdc_table_registry_mutex_);

  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> TEST_CdcTableCoveredTablets() const
      EXCLUDES(cdc_table_registry_mutex_);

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
      const xrepl::StreamId& stream_id, const cdc::GetChangesResponsePB& resp)
      EXCLUDES(cdc_table_mutex_, cdc_table_registry_mutex_);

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
      rpc::RpcContext* rpc, const LeaderEpoch& epoch) EXCLUDES(cdc_table_mutex_);

  // To be called once the record of the slot exists, with 'lock' the one PrepareReplicationSlot
  // returned. Does what the next pass of the CDC bg task would do for the new slot, so that the
  // creation of a slot returns with everything in place.
  Status ReplicationSlotCreated(const CdcTableLock& lock, const LeaderEpoch& epoch);

  // Held by whoever adds tables to an internal stream from outside this class. Not locked if no
  // changes are written to CDC tables.
  CdcTableLock LockInternalStreams() EXCLUDES(cdc_table_mutex_);

  // Adds tables to an internal stream, with their rows in cdc_state and their retention barriers.
  // Their history is kept from here on if the replica identity in their DocDB schema takes before
  // images. That is the one of an ALTER TABLE that is yet to commit, if there is one, which
  // pg_class does not show. 'lock' is the one of LockInternalStreams.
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
      const LeaderEpoch& epoch) EXCLUDES(cdc_table_mutex_);

  // Called when the master is done with a DDL that adds tables to a publication of the database,
  // whether the DDL committed or not.
  void PublicationDdlFinished(const NamespaceId& namespace_id)
      EXCLUDES(publication_ddl_times_mutex_);

 private:
  // The position that the poller of a split tablet reported, by stream and tablet.
  using CdcTableSplitReports =
      std::map<std::pair<xrepl::StreamId, TabletId>, cdc::CdcTablePollerPositionPB>;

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
  };

  using PgClassByReadTime = std::map<HybridTime, PgOidToRelfilenodeAndReplidentMap>;

  // What this class keeps for an internal stream in the current leader term, on top of what is
  // persisted with the stream.
  struct InternalStreamState {
    // Of the CDC table of the database. Empty until the stream first gets a registry entry.
    TableId cdc_table_id;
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
  };

  // What this class keeps for an internal stream without slots in the current leader term.
  struct InactiveStreamState {
    // Of the CDC table of the database, once the stream has a CDC table garbage collection bound.
    TableId cdc_table_id;
    // Whether the stream has had no slot entry in cdc_state since it was last deactivated.
    bool slot_entry_deleted = false;
  };

  // Recomputes the registry of tablets that the CDC table pollers on the tservers poll. A
  // database whose id is slot_creation_namespace_id has a slot that is being created, which is
  // not among its slots yet.
  Status RefreshCdcTableRegistry(const LeaderEpoch& epoch)
      EXCLUDES(cdc_table_mutex_, cdc_table_registry_mutex_);
  Status DoRefreshCdcTableRegistry(
      const LeaderEpoch& epoch, const NamespaceId* slot_creation_namespace_id = nullptr)
      REQUIRES(cdc_table_mutex_) EXCLUDES(cdc_table_registry_mutex_);

  // Brings one internal stream up to date with the slots of its database, and adds its entry to
  // the registry and its CDC table garbage collection bound to gc_bounds if it has them. No bound
  // is computed while a slot of the database is being created.
  //
  // The bound is a time that no slot of the database reads a change from before, now or later:
  // - With slots, the restart time of the stream's slot entry. A slot's restart time never moves
  //   back, and that of the stream never does either: the stream holds the lowest of its slots',
  //   and a slot that is created starts after it.
  // - Without slots, cdc_table_gc_time of the stream, see DeactivateInternalStream. The first slot
  //   that is created later starts after it, see ActivateInternalStream.
  Status RefreshInternalStream(
      const CDCStreamInfoPtr& stream, bool slot_is_being_created,
      const CdcTableSplitReports& split_reports, const LeaderEpoch& epoch,
      cdc::CdcTablePollerRegistryPB* registry, CdcTableGcBounds* gc_bounds)
      REQUIRES(cdc_table_mutex_);

  // Sends each CDC table's tablets its bound when it has risen by cdc_table_gc_interval_ms since
  // it was last sent in this leader term, or when that was kCdcTableGcResendInterval ago.
  void SendCdcTableGcBounds(const CdcTableGcBounds& gc_bounds, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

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

  // The CDC table of the database of the stream. Looked up once per stream, see
  // InternalStreamState::cdc_table_id: it goes through every table.
  Result<TableId> FindCdcTableId(const CDCStreamInfo& stream);

  bool HoldsInternalStreamsLock(const CdcTableLock& lock) const {
    return lock.owns_lock() && lock.mutex() == &cdc_table_mutex_;
  }

  Status PrepareReplicationSlotUnlocked(
      const NamespaceId& namespace_id, const std::optional<std::vector<TableId>>& scope_table_ids,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  // For every database that does not have its internal stream yet: nothing creates the stream when
  // the database is created. PrepareReplicationSlot does, if a slot is created before this has run.
  void CreateMissingInternalStreams(const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  // In the order of their ids, so that every pass takes them in the same order.
  std::vector<CDCStreamInfoPtr> GetInternalStreams() const;

  // The slots of the database that are not being dropped.
  std::vector<SlotScope> GetSlots(const NamespaceId& namespace_id) const;

  // The first slot of a database: the stream gets the catalog tables with its barrier on the sys
  // catalog tablet, and is polled from here on.
  Status ActivateInternalStream(const CDCStreamInfoPtr& stream, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // No slot is left: nothing of the stream is polled, and it gives up its tables and its slot
  // entry. Before the slot entry goes, cdc_table_gc_time of the stream is raised to now: from then
  // on, no slot of the database reads a change that committed before it.
  Status DeactivateInternalStream(const CDCStreamInfoPtr& stream, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // Keeps cdcsdk_ysql_include_new_tables of the stream true while the scope of some slot is every
  // table, so that a table gets its barriers when its tablets are created.
  Status SetIncludeNewTables(
      const CDCStreamInfoPtr& stream, bool include_new_tables, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // Makes the stream have the tables that it does not have yet, with their retention barriers.
  // A table that enters a scope is expected to be in the stream by then, see the class comment.
  // With 'expected_in_stream', one that is not is reported: the changes that it got before its
  // barriers were set here are lost.
  Status EnsureTablesInInternalStream(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids,
      bool expected_in_stream, rpc::RpcContext* rpc, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // Takes out of the stream the tables that are in no scope, and whose changes up to the time
  // they left their last scope are in the CDC table.
  Status ReleaseUnneededTables(
      const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots,
      const CdcTablePolledTablesPB& polled_tables, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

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
      const LeaderEpoch& epoch, CdcTablePolledTablesPB* polled_tables)
      REQUIRES(cdc_table_mutex_);

  // The part of ProcessSysCatalogChanges for a response with changes to the catalog that the
  // tables in scope follow from, which committed at commit_times.
  Status ApplyCatalogChanges(
      const CDCStreamInfoPtr& stream, const std::set<uint64_t>& commit_times,
      const LeaderEpoch& epoch) EXCLUDES(cdc_table_mutex_, cdc_table_registry_mutex_);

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
  // Also run by the heartbeats: a pass of the CDC bg task can take long, and the CDC safe time
  // must keep moving meanwhile.
  void UpdateCdcSafeTimesUnlocked(int64_t leader_term) REQUIRES(cdc_table_registry_mutex_);

  // Every cdc_table_safe_time_persist_interval_secs.
  void PersistCdcSafeTimes(const LeaderEpoch& epoch) EXCLUDES(cdc_table_registry_mutex_);

  // Removes the tables that are in no scope any more, once the CDC table has their changes up to
  // the time they left the last one. Returns whether polled_tables changed.
  bool RemoveStoppedTables(const CDCStreamInfo& stream, CdcTablePolledTablesPB* polled_tables);

  Status PersistPolledTables(
      const CDCStreamInfoPtr& stream, const CdcTablePolledTablesPB& polled_tables,
      const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  Status DoAddTablesToInternalStream(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch, UseAlterTableThrottler use_throttler) REQUIRES(cdc_table_mutex_);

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
      const std::vector<TableId>& releasing_table_ids, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // For a decision that tells all of table_ids the same.
  Result<HybridTime> PersistHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);
  Status FinishHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  // The tablets of required_table_ids have been told to keep their history. Those of
  // removed_table_ids have been told not to, or have nothing to be told any more.
  Status FinishHistoryDecision(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& required_table_ids,
      const std::vector<TableId>& removed_table_ids, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // Tells the tablets of tables that have their rows in cdc_state whether to keep their history,
  // and waits for all of them. A tablet then keeps its history from the time it is told, which
  // is why this is done before the replica identity that needs it can commit.
  Status SetHistoryRetention(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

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
      const CDCStreamInfoPtr& stream, const CdcTablePolledTablets& polled,
      CdcTablePolledTablesPB* polled_tables, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  Master& master_;
  CatalogManager& catalog_manager_;
  SysCatalogTable& sys_catalog_;

  // Held for a whole pass over the streams by the CDC bg task, by the CDC service when it has read
  // a change to the catalog, while a replication slot is created, and while a DDL adds tables to
  // an internal stream. Sys catalog reads and writes and RPCs to tablets are done under it, so it
  // must not be taken with CatalogManager::mutex_ or a catalog entity lock held.
  std::mutex cdc_table_mutex_;

  // Not persisted, and not derived from the tables' current tablets on every pass: a split tablet
  // stays polled until the CDC service tells its poller about the split, which is when its
  // children can take over. A new master leader starts from the current tablets of the polled
  // tables, which are persisted with the stream. See UpdateCdcTablePolledTablets.
  std::unordered_map<xrepl::StreamId, CdcTablePolledTablets> cdc_table_polled_tablets_
      GUARDED_BY(cdc_table_mutex_);
  std::unordered_map<xrepl::StreamId, InternalStreamState> internal_stream_states_
      GUARDED_BY(cdc_table_mutex_);
  std::unordered_map<xrepl::StreamId, InactiveStreamState> inactive_stream_states_
      GUARDED_BY(cdc_table_mutex_);
  // The bound last sent to the tablets of each CDC table, and when, see SendCdcTableGcBounds.
  struct SentCdcTableGcBound {
    HybridTime bound;
    CoarseTimePoint time;
  };
  std::unordered_map<TableId, SentCdcTableGcBound> cdc_table_gc_bounds_sent_
      GUARDED_BY(cdc_table_mutex_);
  // The leader term that the maps above are from.
  int64_t cdc_table_polled_tablets_leader_term_ GUARDED_BY(cdc_table_mutex_) = -1;

  // By database, a time that the changes to the catalog of every DDL that added tables to a
  // publication and that the master is done with committed before, if they committed. Only what
  // this master leader has seen: see ReleaseUnneededTables for why that is enough.
  std::mutex publication_ddl_times_mutex_;
  std::unordered_map<NamespaceId, HybridTime> last_publication_ddl_times_
      GUARDED_BY(publication_ddl_times_mutex_);

  mutable std::mutex cdc_table_registry_mutex_ ACQUIRED_AFTER(cdc_table_mutex_);
  // Not persisted: a new master leader recomputes it.
  // TODO: send each tserver only the entries relevant to it instead of the full registry.
  cdc::CdcTablePollerRegistryPB cdc_table_registry_ GUARDED_BY(cdc_table_registry_mutex_);
  // The version of the last non-empty registry that this master computed: its leader term in the
  // high 32 bits and a count in the low ones. The master and the tservers only compare versions for
  // equality, so a new registry must not reuse a version that some tserver may still hold, from an
  // earlier leader or from earlier in this term: that tserver would keep polling its old tablets.
  // Raft gives a term one leader, and the count only grows within a term. A wall clock version
  // could repeat after the clock steps back.
  uint64_t cdc_table_registry_last_version_ GUARDED_BY(cdc_table_registry_mutex_) = 0;
  // The leader term in which cdc_table_registry_ was last computed.
  std::optional<int64_t> cdc_table_registry_leader_term_ GUARDED_BY(cdc_table_registry_mutex_);
  // From the heartbeats since the last pass of the CDC bg task. The tservers repeat their reports,
  // so nothing is lost by dropping the ones that a pass could not use.
  CdcTableSplitReports cdc_table_split_reports_ GUARDED_BY(cdc_table_registry_mutex_);
  // By internal stream, the time that the catalog changes of its database have been applied to
  // the polled tables and to cdc_table_registry_ up to, in the leader term of the registry. Set
  // after the registry has them, from the safe times of the responses that
  // ProcessSysCatalogChanges was called with. Not under cdc_table_mutex_: see there.
  std::unordered_map<xrepl::StreamId, HybridTime> cdc_table_catalog_safe_times_
      GUARDED_BY(cdc_table_registry_mutex_);
  CdcTableSafeTimeTracker cdc_table_safe_time_tracker_ GUARDED_BY(cdc_table_registry_mutex_);
  // The leader term of the heartbeats that cdc_table_safe_time_tracker_ has the reports of.
  std::optional<int64_t> cdc_table_safe_time_tracker_leader_term_
      GUARDED_BY(cdc_table_registry_mutex_);
  // By internal stream in the registry, the CDC safe time of its database. Starts from the
  // persisted times in each leader term, and only moves forward in it.
  std::unordered_map<xrepl::StreamId, HybridTime> cdc_safe_times_
      GUARDED_BY(cdc_table_registry_mutex_);
  MonoTime cdc_safe_times_computed_at_ GUARDED_BY(cdc_table_registry_mutex_);
  // The leader term in which the tservers get cdc_safe_times_. Not before every live tserver has
  // reported the CDC safe times it hands out, which cdc_safe_times_ are then raised to: a tserver
  // that restarted gets none lower than it handed out before, as long as another one has it.
  std::optional<int64_t> cdc_safe_times_sent_leader_term_ GUARDED_BY(cdc_table_registry_mutex_);
  // Only used by the CDC bg task.
  MonoTime cdc_safe_times_persisted_at_;
};

}  // namespace yb::master
