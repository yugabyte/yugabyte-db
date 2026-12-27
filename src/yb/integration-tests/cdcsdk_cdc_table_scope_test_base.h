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

// The helpers of the tests of the scope of the CDC table and of the layers above it: the
// internal stream of a database, its tables and pollers, the sys catalog poller, history
// retention and restarts.

#pragma once

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/client/table_info.h"

#include "yb/common/ddl_mode-test-util.h"

#include "yb/gutil/dynamic_annotations.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/walltime.h"

#include "yb/integration-tests/cdc_test_util.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/cdcsdk_manager.h"
#include "yb/master/master.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/tserver/tablet_server_options.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tostring.h"
#include "yb/util/tsan_util.h"

#include "yb/integration-tests/cdcsdk_cdc_table_safe_time_test_base.h"

namespace yb::cdc {

// SQL for the uint32 value (QLValuePB::uint32_value) of a column in a before or after image of the
// CDC table, as text.
inline std::string Uint32Value(const std::string& image, int attnum) {
  return Format(
      "(SELECT num::bigint FROM pb_fields((cdc_image_column($0, $1)).value) "
      "WHERE field = 23)::text",
      image, attnum);
}

class CDCSDKCdcTableScopeTest : public CDCSDKCdcTableSafeTimeTest {
 public:
  // StartInserts, paused while pause_inserts_ is set.
  void StartInserts(
      TestThreadHolder* thread_holder, const std::string& table_name,
      const std::string& value_sql = "'a'") {
    CDCSDKCdcTableTest::StartInserts(thread_holder, table_name, value_sql, &pause_inserts_);
  }

  // Stops the pollers of the tablets from sending GetChanges, as PausePollerOf does for one.
  void PausePollersOf(const std::vector<TabletId>& tablet_ids) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) =
        JoinStrings(tablet_ids, ",");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
    ASSERT_OK(WaitForIdlePollersOf(std::set<TabletId>(tablet_ids.begin(), tablet_ids.end())));
  }

  // Creates a replication slot as CreateSlot does, and returns the internal stream of the
  // database, which is the stream that the master and cdc_state have the tables under: the tests
  // ask about that one.
  Result<xrepl::StreamId> CreateSlotOfInternalStream(
      const std::string& publication_name = "pub", const std::string& slot_name = "test_slot_1") {
    RETURN_NOT_OK(CreateSlot(publication_name, slot_name));
    return VERIFY_RESULT(InternalStream())->StreamId();
  }

  // The uuid of the tserver that the master names to poll the sys catalog tablet for the internal
  // stream, by default the one of the test database.
  Result<std::string> SysCatalogPollerUuid(
      const std::optional<xrepl::StreamId>& stream_id = std::nullopt) {
    const auto id =
        stream_id ? *stream_id : VERIFY_RESULT(InternalStream())->StreamId();
    const auto registry = VERIFY_RESULT(
        VERIFY_RESULT(LeaderCatalogManager())->GetCdcsdkManagerImpl().GetCdcTableRegistry());
    for (const auto& stream : registry.streams()) {
      if (stream.stream_id() == id.ToString()) {
        return stream.sys_catalog_poller_ts_uuid();
      }
    }
    return STATUS_FORMAT(NotFound, "Internal stream $0 is not in the registry", id);
  }

  // The running tservers that run a poller of the sys catalog tablet.
  std::vector<size_t> SysCatalogPollingTservers() {
    std::vector<size_t> result;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      if (!test_cluster()->mini_tablet_server(i)->is_started()) {
        continue;
      }
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        if (poller->GetProducerTabletInfo().tablet_id == master::kSysCatalogTabletId) {
          result.push_back(i);
        }
      }
    }
    return result;
  }

  // The safe time of the poller of the sys catalog tablet on the tserver.
  Result<HybridTime> SysCatalogPollerSafeTime(size_t tserver_index) {
    auto* consumer =
        test_cluster()->mini_tablet_server(tserver_index)->server()->GetXClusterConsumer();
    SCHECK(consumer, NotFound, "No xCluster consumer");
    for (const auto& poller : consumer->TEST_ListPollers()) {
      if (poller->GetProducerTabletInfo().tablet_id == master::kSysCatalogTabletId) {
        return poller->GetSafeTime();
      }
    }
    return STATUS_FORMAT(NotFound, "No sys catalog poller on tserver $0", tserver_index);
  }

  // Of a running tserver.
  Result<size_t> TserverIndex(const std::string& uuid) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* tserver = test_cluster()->mini_tablet_server(i);
      if (tserver->is_started() && tserver->server()->permanent_uuid() == uuid) {
        return i;
      }
    }
    return STATUS_FORMAT(NotFound, "No tserver $0", uuid);
  }

  // Returns the uuid of the tserver that polls the sys catalog tablet, once it is one that does
  // not run postgres. The poller stays where the blacklist moves it once the blacklist is
  // cleared. Needs yb_admin_client_.
  Result<std::string> MoveSysCatalogPollerOffPgTserver() {
    auto poller_uuid = VERIFY_RESULT(SysCatalogPollerUuid());
    if (VERIFY_RESULT(TserverIndex(poller_uuid)) == test_cluster_.pg_ts_idx_) {
      const auto pg_tserver = TserverAddress(test_cluster_.pg_ts_idx_);
      RETURN_NOT_OK(yb_admin_client_->ChangeBlacklist(
          {pg_tserver}, true /* add */, false /* blacklist_leader */));
      RETURN_NOT_OK(LoggedWaitFor(
          [&]() -> Result<bool> { return VERIFY_RESULT(SysCatalogPollerUuid()) != poller_uuid; },
          kTimeout, "Wait for the sys catalog poller to leave the tserver that runs postgres"));
      RETURN_NOT_OK(yb_admin_client_->ChangeBlacklist(
          {pg_tserver}, false /* add */, false /* blacklist_leader */));
      poller_uuid = VERIFY_RESULT(SysCatalogPollerUuid());
    }
    const auto poller_index = VERIFY_RESULT(TserverIndex(poller_uuid));
    SCHECK_NE(
        poller_index, test_cluster_.pg_ts_idx_, IllegalState,
        "The sys catalog poller is on the tserver that runs postgres");
    RETURN_NOT_OK(LoggedWaitFor(
        [&] { return SysCatalogPollingTservers() == std::vector<size_t>{poller_index}; },
        kTimeout, "Wait for the sys catalog poller to run on the tserver the master names"));
    return poller_uuid;
  }

  // Inserts the row 'id' into t1, and adds a table with a row to publication pub, which only the
  // sys catalog poller can tell the master about. Both rows arrive in the CDC table, and the CDC
  // safe time, which the catalog safe time holds back, moves past them. For ids from 1 on.
  Status AddPublishedTableAndCheck(pgwrapper::PGConn& conn, int id) {
    const auto table_name = Format("t1_$0", id);
    RETURN_NOT_OK(CreateTestTable(conn, table_name));
    RETURN_NOT_OK(conn.ExecuteFormat("ALTER PUBLICATION pub ADD TABLE $0", table_name));
    RETURN_NOT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, 'a')", table_name, id));
    RETURN_NOT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", id));
    const auto inserted_by = Now();
    RETURN_NOT_OK(WaitForChanges(conn, id, VERIFY_RESULT(TableFilter("t1"))));
    RETURN_NOT_OK(WaitForChanges(conn, 1, VERIFY_RESULT(TableFilter(table_name))));
    RETURN_NOT_OK(WaitForCdcSafeTime(
        test_cluster_.pg_ts_idx_, VERIFY_RESULT(DatabaseOid(conn)), inserted_by));
    return Status::OK();
  }

  // Short intervals for what deletes a hidden tablet: the task that finds that no stream needs it
  // any more, and the one that deletes what nothing keeps.
  void SetHiddenTabletDeletionTestFlags() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_parent_tablet_deletion_task_retry_secs) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 500;
  }

  // For the tests that compact away the history that no stream holds on to. The history barrier
  // of a tablet follows its row in cdc_state closely, from the start.
  void SetHistoryRetentionTestFlags() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  }

  // Whether the master keeps the tablet, hidden, for the stream.
  bool IsTabletRetained(const TabletId& tablet_id) {
    return test_cluster()
        ->mini_master()
        ->catalog_manager_impl()
        .GetTabletHideTime(tablet_id)
        .ok();
  }

  Result<bool> IsTabletDeleted(const TabletId& tablet_id) {
    auto tablet = test_cluster()->mini_master()->catalog_manager_impl().GetTabletInfo(tablet_id);
    if (!tablet.ok()) {
      // The master forgets a deleted tablet after a while.
      if (tablet.status().IsNotFound() || tablet.status().IsDeleted()) {
        return true;
      }
      return tablet.status();
    }
    return (*tablet)->LockForRead()->is_deleted();
  }

  // The tablets are hidden and kept for the stream, and still are after several passes of the
  // task that lets go of the ones that no stream needs.
  void VerifyTabletsStayRetained(const std::vector<TabletId>& tablet_ids) {
    ASSERT_OK(LoggedWaitFor(
        [&] {
          return std::ranges::all_of(
              tablet_ids, [&](const auto& tablet_id) { return IsTabletRetained(tablet_id); });
        },
        kTimeout, Format("Wait for tablets $0 to be hidden", AsString(tablet_ids))));
    SleepFor(5s * kTimeMultiplier);
    for (const auto& tablet_id : tablet_ids) {
      ASSERT_TRUE(IsTabletRetained(tablet_id)) << tablet_id;
      ASSERT_FALSE(ASSERT_RESULT(IsTabletDeleted(tablet_id))) << tablet_id;
    }
  }

  // Waits until the master has deleted the tablets. Their rows in cdc_state go with them.
  Status WaitForTabletsDeleted(const std::vector<TabletId>& tablet_ids) {
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          for (const auto& tablet_id : tablet_ids) {
            if (IsTabletRetained(tablet_id) || !VERIFY_RESULT(IsTabletDeleted(tablet_id))) {
              return false;
            }
          }
          return true;
        },
        kTimeout, Format("Wait for tablets $0 to be deleted", AsString(tablet_ids))));
    for (const auto& tablet_id : tablet_ids) {
      const auto row = VERIFY_RESULT(ReadFromCdcStateTable(stream_id_, tablet_id));
      // What ReadFromCdcStateTable returns for a tablet without a row.
      SCHECK_EQ(
          row.op_id, OpId::Max(), IllegalState,
          Format("Tablet $0 still has a row in cdc_state", tablet_id));
    }
    return Status::OK();
  }

  // The history barrier of every replica of the tablet.
  Result<std::vector<HybridTime>> HistoryBarriers(const TabletId& tablet_id) {
    std::vector<HybridTime> result;
    for (const auto& peer : VERIFY_RESULT(ListTabletPeers(test_cluster(), tablet_id))) {
      result.push_back(peer->get_cdc_sdk_safe_time());
    }
    SCHECK_EQ(
        result.size(), test_cluster()->num_tablet_servers(), IllegalState,
        Format("Tablet $0 does not have a replica on every tserver", tablet_id));
    return result;
  }

  // Per kind of change of the table that table_filter selects: the value of v before and after,
  // and how many changes there are of it.
  Result<std::string> ChangesByValues(
      pgwrapper::PGConn& conn, const std::string& table_filter = "true") {
    return conn.FetchAllAsString(Format(
        "SELECT op, COALESCE($1, '-'), COALESCE($2, '-'), count(*) FROM $0 WHERE $3 "
        "GROUP BY 1, 2, 3 ORDER BY 1, 2, 3",
        master::kPgYbCdcChangesTableName, StringValue("before", kValueAttnum),
        StringValue("after", kValueAttnum), table_filter));
  }

  // Waits until every one of the tablets has a poller, or until none of them has.
  Status WaitForPollers(const std::vector<TabletId>& tablet_ids, bool polled) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto polled_tablets = PolledTablets();
          return std::ranges::all_of(tablet_ids, [&](const auto& tablet_id) {
            return polled_tablets.contains(tablet_id) == polled;
          });
        },
        kTimeout,
        Format("Wait for tablets $0 to be $1", AsString(tablet_ids),
               polled ? "polled" : "no longer polled"));
  }

  // The internal stream of the test database: what has the tables of all its slots, and what the
  // pollers poll.
  Result<master::CDCStreamInfoPtr> InternalStream(const std::string& namespace_name = "") {
    auto& catalog_manager = *VERIFY_RESULT(LeaderCatalogManager());
    const auto& name = namespace_name.empty() ? test_namespace_name : namespace_name;
    for (const auto& stream_id : catalog_manager.GetAllXReplStreamIds()) {
      auto stream = catalog_manager.GetXReplStreamInfo(stream_id);
      if (!stream.ok()) {
        continue;
      }
      {
        auto l = (*stream)->LockForRead();
        if (!l->pb.cdc_table_internal_stream() || l->started_deleting()) {
          continue;
        }
      }
      auto ns = catalog_manager.FindNamespaceById((*stream)->namespace_id());
      if (ns.ok() && (*ns)->name() == name) {
        return *stream;
      }
    }
    return STATUS_FORMAT(NotFound, "Database $0 has no internal stream", name);
  }

  // The replication slots of the test database.
  Result<int64_t> NumSlots(pgwrapper::PGConn& conn) {
    return conn.FetchRow<int64_t>(
        "SELECT count(*) FROM pg_replication_slots WHERE database = current_database()");
  }

  Status DropSlot(const std::string& slot_name) {
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    RETURN_NOT_OK(conn.FetchFormat("SELECT pg_drop_replication_slot('$0')", slot_name));
    return Status::OK();
  }

  // The user tables of the internal stream of the test database.
  Result<std::set<TableId>> InternalStreamTables() {
    auto& catalog_manager = *VERIFY_RESULT(LeaderCatalogManager());
    std::set<TableId> result;
    for (const auto& table_id : VERIFY_RESULT(InternalStream())->table_id()) {
      const auto table = catalog_manager.GetTableInfo(table_id);
      if (table && !table->is_system()) {
        result.insert(table_id);
      }
    }
    return result;
  }

  Status WaitForInternalStreamTables(const std::set<TableId>& table_ids) {
    std::set<TableId> tables;
    auto status = LoggedWaitFor(
        [&]() -> Result<bool> {
          tables = VERIFY_RESULT(InternalStreamTables());
          return tables == table_ids;
        },
        kTimeout, Format("Wait for the internal stream to have tables $0", AsString(table_ids)));
    return status.ok() ? status : status.CloneAndAppend(Format("It has $0", AsString(tables)));
  }

  // The tablets that the stream has a row for in cdc_state. The slot entry counts as one, under
  // kCDCSDKSlotEntryTabletId.
  Result<std::set<TabletId>> CdcStateTablets(const xrepl::StreamId& stream_id) {
    auto cdc_state_table = MakeCDCStateTable(test_client());
    Status iteration_status;
    std::set<TabletId> result;
    for (auto entry : VERIFY_RESULT(cdc_state_table.GetTableRange({}, &iteration_status))) {
      RETURN_NOT_OK(entry);
      if (entry->key.stream_id == stream_id) {
        result.insert(entry->key.tablet_id);
      }
    }
    RETURN_NOT_OK(iteration_status);
    return result;
  }

  Status WaitForCdcStateTablets(
      const xrepl::StreamId& stream_id, const std::set<TabletId>& tablet_ids) {
    std::set<TabletId> tablets;
    auto status = LoggedWaitFor(
        [&]() -> Result<bool> {
          tablets = VERIFY_RESULT(CdcStateTablets(stream_id));
          return tablets == tablet_ids;
        },
        kTimeout,
        Format("Wait for stream $0 to have rows in cdc_state for $1", stream_id,
               AsString(tablet_ids)));
    return status.ok() ? status : status.CloneAndAppend(Format("It has $0", AsString(tablets)));
  }

  // The time that the slot starts from: a reader of the slot asks for the changes that commit
  // after it.
  Result<HybridTime> SlotStartTime(const xrepl::StreamId& slot_id) {
    const auto stream = VERIFY_RESULT(GetCDCStream(slot_id));
    SCHECK(
        stream.stream().has_cdcsdk_consistent_snapshot_time(), IllegalState,
        "The slot has no consistent snapshot time");
    return HybridTime(stream.stream().cdcsdk_consistent_snapshot_time());
  }

  // All the pollers, of user tablets and of the sys catalog tablet, on all the tservers.
  size_t NumPollers() {
    size_t result = 0;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      if (!test_cluster()->mini_tablet_server(i)->is_started()) {
        continue;
      }
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      result += consumer ? consumer->TEST_ListPollers().size() : 0;
    }
    return result;
  }

  // Rows that one thread inserts one statement after the other, so that a row with a higher id
  // commits later. Each id is recorded with a time from before its insert.
  struct OrderedInserts {
    std::mutex mutex;
    std::map<int, HybridTime> started_at;
  };

  // Inserts ids 1, 2, 3, ... until stopped: one row on its own, then three in a transaction that
  // spans tablets, and so on.
  void StartOrderedInserts(
      TestThreadHolder* thread_holder, const std::string& table_name, OrderedInserts* inserts) {
    thread_holder->AddThreadFunctor(
        [this, table_name, inserts, &stop = thread_holder->stop_flag()] {
          auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
          for (int id = 1; !stop.load(std::memory_order_acquire); id += 4) {
            const auto started_at = Now();
            {
              std::lock_guard l(inserts->mutex);
              for (int i = id; i < id + 4; ++i) {
                inserts->started_at[i] = started_at;
              }
            }
            // A failed statement leaves ids out, which changes nothing about the order.
            auto status = conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, 'a')", table_name, id);
            if (status.ok()) {
              status = conn.Execute("BEGIN");
            }
            if (status.ok()) {
              status = conn.ExecuteFormat(
                  "INSERT INTO $0 SELECT i, 'a' FROM generate_series($1, $2) i", table_name,
                  id + 1, id + 3);
            }
            if (status.ok()) {
              status = conn.Execute("COMMIT");
            }
            if (!status.ok()) {
              LOG(INFO) << "Inserts from id " << id << " failed: " << status;
              ASSERT_OK(conn.Execute("ROLLBACK"));
            }
            SleepFor(10ms);
          }
        });
  }

  // For a table that entered the scope of a slot while StartOrderedInserts was inserting into it.
  // 'time' is the time that the slot starts from: every row that commits after it has to be in
  // the CDC table, which is every row from the first one whose insert began after it. Of the rows
  // before that one, some can be there and others not: each tablet of the table is polled from
  // when it was set up for the stream. That is before the slot starts, but later for a tablet that
  // had no leader at the time than for the others.
  void VerifyOrderedInsertsFrom(
      pgwrapper::PGConn& conn, const std::string& table_name, const std::string& table_filter,
      OrderedInserts* inserts, HybridTime time) {
    std::optional<int> first_id;
    {
      std::lock_guard l(inserts->mutex);
      const auto it = std::ranges::find_if(
          inserts->started_at, [time](const auto& insert) { return insert.second > time; });
      if (it != inserts->started_at.end()) {
        first_id = it->first;
      }
    }
    ASSERT_TRUE(first_id.has_value())
        << "No insert into " << table_name << " began after " << time;
    LOG(INFO) << "The rows of " << table_name << " from " << *first_id
              << " on were inserted after " << time << ", which the slot starts from";
    ASSERT_NO_FATALS(VerifyInsertsFrom(conn, table_name, table_filter, *first_id));
  }

  // Whether the table is one of those that the master has polled for the stream.
  Result<bool> IsTablePolled(const TableId& table_id) {
    auto stream = VERIFY_RESULT(
        VERIFY_RESULT(LeaderCatalogManager())->GetXReplStreamInfo(stream_id_));
    auto l = stream->LockForRead();
    return std::ranges::any_of(
        l->pb.cdc_table_polled_tables().tables(),
        [&table_id](const auto& table) { return table.table_id() == table_id; });
  }

  // A table as the tests refer to it once it may have been dropped.
  struct TestTable {
    TableId table_id;
    std::vector<TabletId> tablet_ids;
    // Selects the changes of the table in the CDC table.
    std::string filter;
  };

  Result<TestTable> GetTestTable(const std::string& table_name) {
    auto table = VERIFY_RESULT(GetTable(&test_cluster_, test_namespace_name, table_name));
    return TestTable{
        .table_id = table.table_id(),
        .tablet_ids = VERIFY_RESULT(TabletIds(table_name)),
        .filter = VERIFY_RESULT(TableFilter(table_name))};
  }

  // Waits until the master has the table polled and each of its tablets has a poller, or until
  // the master no longer has it polled and none of its tablets has a poller.
  Status WaitForPolling(const TestTable& table, bool polled) {
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(IsTablePolled(table.table_id)) == polled; },
        kTimeout,
        Format("Wait for table $0 to be $1", table.table_id,
               polled ? "polled" : "no longer polled")));
    return WaitForPollers(table.tablet_ids, polled);
  }

  // The number of rows with an id in [first_id, last_id] whose insert is in the CDC table, for the
  // table that table_filter selects.
  Result<int64_t> CountInserts(
      pgwrapper::PGConn& conn, const std::string& table_filter, int first_id, int last_id) {
    return CountChanges(
        conn, Format(
                  "$0 AND op = 'I' AND ($1)::int BETWEEN $2 AND $3", table_filter,
                  Int32Value("after", kIdAttnum), first_id, last_id));
  }

  Status InsertRows(
      pgwrapper::PGConn& conn, const std::string& table_name, int first_id, int last_id) {
    return conn.ExecuteFormat(
        "INSERT INTO $0 SELECT i, 'a' FROM generate_series($1, $2) i", table_name, first_id,
        last_id);
  }

  // Two tables with one tablet each, a publication for the given tables, and a slot.
  void SetUpTwoTables(pgwrapper::PGConn& conn, const std::string& published_tables) {
    ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
    ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
    ASSERT_OK(conn.ExecuteFormat("CREATE PUBLICATION pub FOR $0", published_tables));
    stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
    ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(ASSERT_RESULT(DatabaseOid(conn))));
  }

  // The DocDB table that the relation is stored in now, as the connection sees it. A statement
  // that rewrites the relation gives it another one, with other tablets.
  Result<TestTable> GetCurrentTestTable(pgwrapper::PGConn& conn, const std::string& table_name) {
    const auto relfilenode = VERIFY_RESULT(conn.FetchRow<pgwrapper::PGOid>(
        Format("SELECT relfilenode FROM pg_class WHERE oid = '$0'::regclass", table_name)));
    TestTable table;
    table.table_id = GetPgsqlTableId(VERIFY_RESULT(DatabaseOid(conn)), relfilenode);
    table.filter = Format("relfilenode = $0", relfilenode);
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(test_client()->GetTabletsFromTableId(table.table_id, 0, &tablets));
    for (const auto& tablet : tablets) {
      table.tablet_ids.push_back(tablet.tablet_id());
    }
    return table;
  }

  // The number of tables that the master has polled for the stream.
  Result<int> NumPolledTables() {
    auto stream = VERIFY_RESULT(
        VERIFY_RESULT(LeaderCatalogManager())->GetXReplStreamInfo(stream_id_));
    return stream->LockForRead()->pb.cdc_table_polled_tables().tables_size();
  }

  // The rows of a table made by CreateTestTable, as "id:v" in the order of the ids.
  Result<std::string> TableRows(pgwrapper::PGConn& conn, const std::string& table_name) {
    return conn.FetchRow<std::string>(Format(
        "SELECT coalesce(string_agg(id || ':' || v, ',' ORDER BY id), '') FROM $0", table_name));
  }

  // The rows that the selected changes of one DocDB table leave when they are applied to an
  // empty table in the order they committed in, in the form of TableRows. A change that is
  // missing from the CDC table shows as a row that is missing, is left over, or has an old value.
  Result<std::string> ReplayChanges(
      pgwrapper::PGConn& conn, const std::string& table_filter,
      const std::string& changes_filter = "true") {
    return conn.FetchRow<std::string>(Format(
        "SELECT coalesce(string_agg(id || ':' || v, ',' ORDER BY id), '') FROM ("
        "  SELECT DISTINCT ON (id) id, op, v FROM ("
        "    SELECT coalesce(($1)::int, ($2)::int) AS id, op, $3 AS v,"
        "           commit_time, record_time, write_id"
        "    FROM $0 WHERE $4 AND $5) changes"
        "  ORDER BY id, commit_time DESC, record_time DESC, write_id DESC) last_changes "
        "WHERE op <> 'D'",
        master::kPgYbCdcChangesTableName, Int32Value("after", kIdAttnum),
        Int32Value("before", kIdAttnum), StringValue("after", kValueAttnum), table_filter,
        changes_filter));
  }

  // Inserts, updates and deletes rows, with single statements and in a transaction, each over
  // several tablets. The new rows have ids from first_id on, and rows from earlier calls are
  // updated and deleted too.
  Status ChangeRows(pgwrapper::PGConn& conn, const std::string& table_name, int first_id) {
    RETURN_NOT_OK(InsertRows(conn, table_name, first_id, first_id + 9));
    RETURN_NOT_OK(conn.ExecuteFormat("UPDATE $0 SET v = 'b' WHERE id % 3 = 0", table_name));
    RETURN_NOT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE id % 7 = 0", table_name));
    RETURN_NOT_OK(conn.Execute("BEGIN"));
    RETURN_NOT_OK(InsertRows(conn, table_name, first_id + 10, first_id + 19));
    RETURN_NOT_OK(conn.ExecuteFormat("UPDATE $0 SET v = v || 'c' WHERE id % 5 = 0", table_name));
    RETURN_NOT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE id % 11 = 0", table_name));
    return conn.Execute("COMMIT");
  }

  void TestBeforeImagesOfSplitTablet(bool restart_master);

  // Creates table (id int primary key, v text, w text) with one tablet. It has the replica
  // identity that a table is created with, CHANGE.
  Status CreateThreeColumnTable(pgwrapper::PGConn& conn, const std::string& name) {
    return conn.ExecuteFormat(
        "CREATE TABLE $0 (id INT PRIMARY KEY, v TEXT, w TEXT) SPLIT INTO 1 TABLETS", name);
  }

  // The changes of a table made by CreateThreeColumnTable, in commit order. Each is its kind and
  // the values of v and w before and after it, with '-' for a column that the image is without:
  // "U a/x b/x" is an update of v that has the whole row before and after, and "U -/- b/-" one
  // that has the new value of v and nothing else.
  Result<std::string> ImagesInOrder(pgwrapper::PGConn& conn, const std::string& table_filter) {
    constexpr int kWAttnum = 3;
    return conn.FetchAllAsString(Format(
        "SELECT op::text || ' ' || COALESCE($1, '-') || '/' || COALESCE($2, '-') || ' ' || "
        "COALESCE($3, '-') || '/' || COALESCE($4, '-') FROM $0 WHERE $5 "
        "ORDER BY commit_time, record_time, write_id",
        master::kPgYbCdcChangesTableName, StringValue("before", kValueAttnum),
        StringValue("before", kWAttnum), StringValue("after", kValueAttnum),
        StringValue("after", kWAttnum), table_filter));
  }

  // For the tests that wait for a table to stop keeping its history: its row in cdc_state, which
  // is what tells that its changes are polled, is written with every GetChanges.
  void SetHistoryReleaseTestFlags() {
    SetHistoryRetentionTestFlags();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  }

  // Whether each replica of the tablet has been told to keep the history of its table for before
  // images.
  Result<std::vector<bool>> HistoryKept(const TabletId& tablet_id) {
    std::vector<bool> result;
    for (const auto& peer : VERIFY_RESULT(ListTabletPeers(test_cluster(), tablet_id))) {
      result.push_back(peer->tablet_metadata()->IsCdcHistoryRetentionRequired());
    }
    SCHECK_EQ(
        result.size(), test_cluster()->num_tablet_servers(), IllegalState,
        Format("Tablet $0 does not have a replica on every tserver", tablet_id));
    return result;
  }

  // Waits until every replica of the tablet keeps the history of its table and has a history
  // barrier, or until none does and none has one.
  Status WaitForHistoryKept(const TabletId& tablet_id, bool kept) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto kept_by_replicas = VERIFY_RESULT(HistoryKept(tablet_id));
          const auto barriers = VERIFY_RESULT(HistoryBarriers(tablet_id));
          return std::ranges::all_of(kept_by_replicas, [kept](bool value) {
                   return value == kept;
                 }) &&
                 std::ranges::all_of(
                     barriers, [kept](const auto& barrier) { return barrier.is_valid() == kept; });
        },
        kTimeout,
        Format("Wait for the replicas of tablet $0 to $1 their history", tablet_id,
               kept ? "keep" : "stop keeping"));
  }

  // Every replica of the tablet keeps its history, with a barrier, and still does after several
  // passes of what moves the barriers and of what gives up the history of a table.
  void VerifyHistoryStaysKept(const TabletId& tablet_id) {
    ASSERT_OK(WaitForHistoryKept(tablet_id, true));
    SleepFor(5s * kTimeMultiplier);
    for (const auto kept : ASSERT_RESULT(HistoryKept(tablet_id))) {
      ASSERT_TRUE(kept);
    }
    for (const auto& barrier : ASSERT_RESULT(HistoryBarriers(tablet_id))) {
      ASSERT_TRUE(barrier.is_valid());
    }
  }

  // A table made by CreateThreeColumnTable, in the publication of a slot.
  Result<TestTable> SetUpThreeColumnTable(pgwrapper::PGConn& conn) {
    RETURN_NOT_OK(CreateThreeColumnTable(conn, "t1"));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    stream_id_ = VERIFY_RESULT(CreateSlotOfInternalStream());
    return GetTestTable("t1");
  }

  // The tservers that a test can stop. The one that runs postgres is not among them: the
  // connections of the test go through it.
  std::vector<size_t> RestartableTservers() {
    std::vector<size_t> result;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      if (i != test_cluster_.pg_ts_idx_) {
        result.push_back(i);
      }
    }
    return result;
  }

  void StopTserver(size_t tserver_index) {
    LOG(INFO) << "Stopping tserver " << tserver_index;
    test_cluster()->mini_tablet_server(tserver_index)->Shutdown();
  }

  Status StartTserver(size_t tserver_index) {
    LOG(INFO) << "Starting tserver " << tserver_index;
    auto* tserver = test_cluster()->mini_tablet_server(tserver_index);
    RETURN_NOT_OK(tserver->Start());
    RETURN_NOT_OK(tserver->WaitStarted());
    return test_cluster()->WaitForAllTabletServers();
  }

  // The master is down for the given time. A tserver may be down as well.
  Status StopAndStartMaster(MonoDelta downtime) {
    LOG(INFO) << "Stopping the master for " << downtime;
    test_cluster()->mini_master()->Shutdown();
    SleepFor(downtime);
    return test_cluster()->StartMasters();
  }

  // The rows of the table with an id from first_id on are all in the CDC table as inserts.
  void VerifyInsertsFrom(
      pgwrapper::PGConn& conn, const std::string& table_name, const std::string& table_filter,
      int first_id) {
    const auto num_rows = ASSERT_RESULT(conn.FetchRow<int64_t>(
        Format("SELECT count(*) FROM $0 WHERE id >= $1", table_name, first_id)));
    ASSERT_GT(num_rows, 0);
    ASSERT_EQ(
        ASSERT_RESULT(CountInserts(
            conn, table_filter, first_id, std::numeric_limits<int32_t>::max())),
        num_rows)
        << "Rows of " << table_name << " from " << first_id << " on";
  }

  // The rows of the CDC table selected by the filter: their keys and their images.
  Result<std::string> CdcTableRows(pgwrapper::PGConn& conn, const std::string& table_filter) {
    return conn.FetchAllAsString(Format(
        "SELECT bucket_id, commit_time, transaction_id, record_time, write_id, relfilenode, "
        "encode(row_ybctid, 'hex'), op, encode(before, 'hex'), encode(after, 'hex') FROM $0 "
        "WHERE $1 ORDER BY 1, 2, 3, 4, 5, 6, 7",
        master::kPgYbCdcChangesTableName, table_filter));
  }

  // Of the internal stream of the test database, in the tests that ask the master about it.
  xrepl::StreamId stream_id_ = xrepl::StreamId::Nil();

  // While set, the threads of StartInserts insert nothing.
  std::atomic<bool> pause_inserts_{false};
};

}  // namespace yb::cdc
