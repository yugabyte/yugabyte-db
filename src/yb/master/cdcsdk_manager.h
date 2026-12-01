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

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/pg_types.h"

#include "yb/gutil/ref_counted.h"

#include "yb/master/cdcsdk_manager_if.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"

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
// A database has one internal stream and any number of replication slots (SysCDCStreamEntryPB has
// what each of them is made of). The scope of a slot is the tables whose changes it can be asked
// for: those of the publication it is bound to, or every table if it is bound to none. The tables
// that are polled are those in the scope of at least one slot. The internal stream has at least
// those tables, and with them the retention barriers that their pollers rely on.
//
// A change must not be lost between a table entering a scope and its pollers starting. Two things
// have to hold for that, for every table and every time from which a slot can ask for its changes:
// - The table is in the internal stream, with its barriers, before that time. What does that is
//   the creation of a slot (PrepareReplicationSlot), the DDL that adds a table to a publication
//   (CatalogManager::AlterPublicationAddTables), and the creation of a tablet for a table that is
//   created or rewritten (CatalogManager::CDCSDKStreamTakesNewTable).
// - The tablets of the table are in the registry before the CDC safe time of the database gets
//   past that time, since a reader takes the changes up to the CDC safe time to be complete. They
//   hold it back until their pollers have a safe time of their own. For a slot, they are added
//   before the slot gets the time it starts from. For a change to the catalog, see
//   ProcessSysCatalogChanges.
class CdcsdkManager : public CdcsdkManagerIf {
 public:
  using CdcTableLock = std::unique_lock<std::mutex>;

  explicit CdcsdkManager(
      Master& master, CatalogManager& catalog_manager, SysCatalogTable& sys_catalog);

  ~CdcsdkManager() override;

  void RunBgTasks(const LeaderEpoch& epoch) override;

  // Adds the CDC table poller registry if the tserver has not applied the current version, and
  // takes the tserver's reports of split tablets.
  void FillHeartbeatResponse(const TSHeartbeatRequestPB& req, TSHeartbeatResponsePB* resp)
      EXCLUDES(cdc_table_registry_mutex_);

  // The registry, for the xCluster safe time service, which computes the CDC safe time of a
  // database over the tablets in it. Fails until the registry has been computed in the current
  // leader term: an older one, or none, must not pass for the tablets that are polled now.
  Result<cdc::CdcTablePollerRegistryPB> GetCdcTableRegistry() const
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

  // To be called with the lock of PrepareReplicationSlot held, once the record of the slot
  // exists. Does what the next pass of the CDC bg task would do for the new slot, so that the
  // creation of a slot returns with everything in place.
  Status ReplicationSlotCreated(const LeaderEpoch& epoch);

  // Held by whoever adds tables to an internal stream from outside this class. Not locked if no
  // changes are written to CDC tables.
  CdcTableLock LockInternalStreams() EXCLUDES(cdc_table_mutex_);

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

  // What this class keeps for an internal stream in the current leader term, on top of what is
  // persisted with the stream.
  struct InternalStreamState {
    // The slots that the polled tables were last brought in line with.
    std::optional<std::set<xrepl::StreamId>> slot_ids;
    // Every change to the catalog of the database that committed at or before this time has been
    // applied to the polled tables. From the safe times of the responses that
    // ProcessSysCatalogChanges was called with.
    HybridTime catalog_watermark = HybridTime::kMin;
    // The tables of the stream that were found to be in no scope, with the time they were found
    // so at. See ReleaseUnneededTables.
    std::map<TableId, HybridTime> release_candidates;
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
  // the registry if it has one.
  Status RefreshInternalStream(
      const CDCStreamInfoPtr& stream, bool slot_is_being_created,
      const CdcTableSplitReports& split_reports, const LeaderEpoch& epoch,
      cdc::CdcTablePollerRegistryPB* registry) REQUIRES(cdc_table_mutex_);

  // Brings the polled tablets of a stream up to date:
  // - adds the tablets of the tables that are polled now and were not before,
  // - removes the tablets of the tables that are no longer polled,
  // - replaces each tablet whose poller reported a split with both its children.
  Status UpdateCdcTablePolledTablets(
      const xrepl::StreamId& stream_id, const CdcTablePolledTablesPB& polled_tables,
      const CdcTableSplitReports& split_reports, CdcTablePolledTablets* polled);

  // The parts of the registry entry of an internal stream that are computed once: everything but
  // the tables and their tablets.
  Result<cdc::CdcTableStreamEntryPB> ComputeCdcTableStreamEntry(const CDCStreamInfo& stream);

  Status PrepareReplicationSlotUnlocked(
      const NamespaceId& namespace_id, const std::optional<std::vector<TableId>>& scope_table_ids,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  // Every database gets its internal stream when it is created. The ones that were created
  // before the changes of databases were written to CDC tables get it here too.
  void CreateMissingInternalStreams(const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  // In the order of their ids, so that every pass takes them in the same order.
  std::vector<CDCStreamInfoPtr> GetInternalStreams() const;

  // The slots of the database that are not being dropped.
  std::vector<SlotScope> GetSlots(const NamespaceId& namespace_id) const;

  // The first slot of a database: the stream gets the catalog tables with its barrier on the sys
  // catalog tablet, and is polled from here on.
  Status ActivateInternalStream(const CDCStreamInfoPtr& stream, const LeaderEpoch& epoch)
      REQUIRES(cdc_table_mutex_);

  // No slot is left: nothing of the stream is polled, and it gives up its tables.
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
  Result<std::set<TableId>> ReadTablesInScope(
      const CDCStreamInfo& stream, const std::vector<SlotScope>& slots, HybridTime time);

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

  // Removes the tables that are in no scope any more, once the CDC table has their changes up to
  // the time they left the last one. Returns whether polled_tables changed.
  bool RemoveStoppedTables(const CDCStreamInfo& stream, CdcTablePolledTablesPB* polled_tables);

  Status PersistPolledTables(
      const CDCStreamInfoPtr& stream, const CdcTablePolledTablesPB& polled_tables,
      const LeaderEpoch& epoch) REQUIRES(cdc_table_mutex_);

  Master& master_;
  CatalogManager& catalog_manager_;
  SysCatalogTable& sys_catalog_;

  // Held for a whole pass over the streams by the CDC bg task, by the CDC service when it has read
  // a change to the catalog, while a replication slot is created, and while a DDL adds tables to
  // an internal stream. Sys catalog reads and writes and RPCs to tablets are done under it, so it
  // must not be taken with CatalogManager::mutex_ or a catalog entity lock held.
  std::mutex cdc_table_mutex_;

  std::unordered_map<xrepl::StreamId, cdc::CdcTableStreamEntryPB> cdc_table_stream_entries_
      GUARDED_BY(cdc_table_mutex_);

  // Not persisted, and not derived from the tables' current tablets on every pass: a split tablet
  // stays polled until the CDC service tells its poller about the split, which is when its
  // children can take over. A new master leader starts from the current tablets of the polled
  // tables, which are persisted with the stream. See UpdateCdcTablePolledTablets.
  std::unordered_map<xrepl::StreamId, CdcTablePolledTablets> cdc_table_polled_tablets_
      GUARDED_BY(cdc_table_mutex_);
  std::unordered_map<xrepl::StreamId, InternalStreamState> internal_stream_states_
      GUARDED_BY(cdc_table_mutex_);
  // The leader term that the two maps above are from.
  int64_t cdc_table_polled_tablets_leader_term_ GUARDED_BY(cdc_table_mutex_) = -1;

  // By database, a time that the changes to the catalog of every DDL that added tables to a
  // publication and that the master is done with committed before, if they committed. Only what
  // this master leader has seen: see ReleaseUnneededTables for why that is enough.
  std::mutex publication_ddl_times_mutex_;
  std::unordered_map<NamespaceId, HybridTime> last_publication_ddl_times_
      GUARDED_BY(publication_ddl_times_mutex_);

  mutable std::mutex cdc_table_registry_mutex_ ACQUIRED_AFTER(cdc_table_mutex_);
  // Not persisted: a new master leader recomputes it. Its version is derived from the wall clock
  // so that it differs from the versions an earlier leader handed out.
  // TODO: send each tserver only the entries relevant to it instead of the full registry.
  cdc::CdcTablePollerRegistryPB cdc_table_registry_ GUARDED_BY(cdc_table_registry_mutex_);
  // The leader term in which cdc_table_registry_ was last computed.
  std::optional<int64_t> cdc_table_registry_leader_term_ GUARDED_BY(cdc_table_registry_mutex_);
  // From the heartbeats since the last pass of the CDC bg task. The tservers repeat their reports,
  // so nothing is lost by dropping the ones that a pass could not use.
  CdcTableSplitReports cdc_table_split_reports_ GUARDED_BY(cdc_table_registry_mutex_);
};

}  // namespace yb::master
