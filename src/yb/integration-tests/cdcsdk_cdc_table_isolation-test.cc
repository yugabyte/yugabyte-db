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

// Tests that a database whose CDC table polling fails, or waits, does not hold up another one.

#include <atomic>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "yb/integration-tests/cdcsdk_cdc_table_scope_test_base.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

DECLARE_uint32(TEST_cdcsdk_fail_cdc_table_refresh_of_database);
DECLARE_bool(TEST_enable_sync_points);
DECLARE_int32(cdc_table_sys_catalog_poller_request_timeout_ms);

namespace yb::cdc {

using master::CdcTableDatabaseHealth;

// The test database is the one that has to go on. The other one, called bad here, is the one that
// something happens to. Both have table t1 with one tablet, in publication pub, and a slot of it.
class CDCSDKCdcTableIsolationTest : public CDCSDKCdcTableScopeTest {
 protected:
  void SetUpTwoDatabases() {
    ASSERT_OK(SetUpCluster());
    conn_.emplace(ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name)));
    // Before any slot exists: creating a database writes its whole catalog to the sys catalog
    // tablet, which the poller of that tablet takes long to get past.
    ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0", kBadDatabase));
    bad_conn_.emplace(ASSERT_RESULT(test_cluster_.ConnectToDB(kBadDatabase)));
    ASSERT_OK(bad_conn_->Execute(kImageFunctionsSql));
    for (auto* conn : {&*conn_, &*bad_conn_}) {
      ASSERT_OK(CreateTestTable(*conn, "t1", 1 /* num_tablets */));
      ASSERT_OK(conn->Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    }
    ASSERT_OK(CreateSlotIn(kBadDatabase, "bad_slot"));
    ASSERT_OK(CreateSlotIn(test_namespace_name, "slot"));
    oid_ = ASSERT_RESULT(DatabaseOid(*conn_));
    bad_oid_ = ASSERT_RESULT(DatabaseOid(*bad_conn_));
    t1_ = ASSERT_RESULT(GetCurrentTestTable(*conn_, "t1"));
    bad_t1_ = ASSERT_RESULT(GetCurrentTestTable(*bad_conn_, "t1"));
    ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(oid_));
    ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(bad_oid_));
  }

  Status CreateSlotIn(const std::string& database, const std::string& slot) {
    return ResultToStatus(CreateConsistentSnapshotStreamWithReplicationSlot(
        slot, CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT, false /* verify_snapshot_name */, database,
        "pgoutput", "pub"));
  }

  void SetRefreshFails(bool fails) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_fail_cdc_table_refresh_of_database) =
        fails ? bad_oid_ : 0;
  }

  // nullopt if the changes of the database are not polled.
  Result<std::optional<CdcTableDatabaseHealth>> Health(PgOid database_oid) {
    const auto statuses = VERIFY_RESULT(LeaderCatalogManager())
                              ->GetCdcsdkManagerImpl()
                              .GetCdcTableDatabaseStatuses();
    const auto it = statuses.find(GetPgsqlNamespaceId(database_oid));
    return it == statuses.end() ? std::nullopt : std::make_optional(it->second.health);
  }

  Status WaitForHealth(PgOid database_oid, std::optional<CdcTableDatabaseHealth> health) {
    return LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(Health(database_oid)) == health; }, kTimeout,
        Format("Wait for database $0 to be $1", database_oid, health));
  }

  // Everything that a database needs its registry entry, its lock and its CDC safe time for works
  // in the test database.
  void CheckOtherDatabaseGoesOn(const std::string& suffix) {
    ASSERT_OK(CreateSlotIn(test_namespace_name, "slot_" + suffix));
    const auto table_name = "added_" + suffix;
    ASSERT_OK(CreateTestTable(*conn_, table_name, 1 /* num_tablets */));
    ASSERT_OK(conn_->ExecuteFormat("ALTER PUBLICATION pub ADD TABLE $0", table_name));
    ASSERT_OK(InsertRows(*conn_, table_name, 1, 10));
    const auto table = ASSERT_RESULT(GetCurrentTestTable(*conn_, table_name));
    const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, oid_, Now()));
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            *conn_, Format("$0 AND commit_time <= $1", table.filter, safe_time.ToUint64()))),
        10);
    ASSERT_EQ(ASSERT_RESULT(Health(oid_)), CdcTableDatabaseHealth::kOk);
  }

  // The CDC safe time of the bad database stays where it is.
  void CheckBadSafeTimeIsHeld() {
    // For one that is on its way.
    SleepFor(2s * kTimeMultiplier);
    const auto held = ASSERT_RESULT(MasterCdcSafeTime(bad_oid_));
    SleepFor(5s * kTimeMultiplier);
    ASSERT_EQ(ASSERT_RESULT(MasterCdcSafeTime(bad_oid_)), held);
  }

  // The rows with ids from 1 to last_id are in the CDC table once the CDC safe time of the bad
  // database is past them.
  void CheckBadDatabaseHasCaughtUp(const TestTable& table, int last_id) {
    ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kOk));
    const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, bad_oid_, Now()));
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            *bad_conn_, Format("$0 AND commit_time <= $1", table.filter, safe_time.ToUint64()))),
        last_id);
    ASSERT_EQ(ASSERT_RESULT(CountInserts(*bad_conn_, table.filter, 1, last_id)), last_id);
  }

  const std::string kBadDatabase = "bad_db";
  std::optional<pgwrapper::PGConn> conn_;
  std::optional<pgwrapper::PGConn> bad_conn_;
  PgOid oid_ = kPgInvalidOid;
  PgOid bad_oid_ = kPgInvalidOid;
  TestTable t1_;
  TestTable bad_t1_;
};

// The registry entry of one database cannot be refreshed. The tables that it had are still
// streamed, and its CDC safe time moves. It gets no slot. A table that is added to its publication
// holds its CDC safe time until the refresh works, and no change of that table is missing then. The
// other database gets a slot and a table, and has a tablet split.
TEST_F(CDCSDKCdcTableIsolationTest, RefreshOfOneDatabaseFails) {
  SetTabletSplitTestFlags();
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  SetRefreshFails(true);
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kStale));

  ASSERT_OK(InsertRows(*bad_conn_, "t1", 1, 10));
  ASSERT_RESULT(WaitForCdcSafeTime(0, bad_oid_, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(*bad_conn_, bad_t1_.filter)), 10);
  ASSERT_NOK(CreateSlotIn(kBadDatabase, "bad_slot_2"));

  ASSERT_OK(CreateTestTable(*bad_conn_, "t2", 1 /* num_tablets */));
  ASSERT_OK(bad_conn_->Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  const auto added_by = Now();
  ASSERT_OK(InsertRows(*bad_conn_, "t2", 1, 10));

  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("during_failure"));
  // A tablet without rows does not split.
  ASSERT_OK(InsertRows(*conn_, "t1", 1, 100));
  ASSERT_NO_FATALS(SplitTablet("t1", t1_.tablet_ids[0], 2 /* expected_num_tablets */));
  ASSERT_OK(InsertRows(*conn_, "t1", 101, 200));
  const auto split_tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_OK(WaitForPollers(split_tablet_ids, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, oid_, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(*conn_, t1_.filter)), 200);

  ASSERT_NO_FATALS(CheckBadSafeTimeIsHeld());
  ASSERT_LT(ASSERT_RESULT(MasterCdcSafeTime(bad_oid_)), added_by);
  ASSERT_EQ(ASSERT_RESULT(Health(bad_oid_)), CdcTableDatabaseHealth::kStale);

  SetRefreshFails(false);
  const auto bad_t2 = ASSERT_RESULT(GetCurrentTestTable(*bad_conn_, "t2"));
  ASSERT_NO_FATALS(CheckBadDatabaseHasCaughtUp(bad_t2, 10));
  ASSERT_OK(CreateSlotIn(kBadDatabase, "bad_slot_3"));
}

// A master becomes the leader while the refresh of one database fails, so it has no registry entry
// for that database. The tservers keep the pollers they have, and the CDC safe time stays.
TEST_F(CDCSDKCdcTableIsolationTest, NewMasterLeaderWhileRefreshFails) {
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  ASSERT_OK(InsertRows(*bad_conn_, "t1", 1, 10));
  ASSERT_RESULT(WaitForCdcSafeTime(0, bad_oid_, Now()));
  SetRefreshFails(true);
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kStale));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kUnloaded));
  ASSERT_OK(WaitForHealth(oid_, CdcTableDatabaseHealth::kOk));

  ASSERT_OK(InsertRows(*bad_conn_, "t1", 11, 20));
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("after_restart"));
  ASSERT_NO_FATALS(CheckBadSafeTimeIsHeld());
  ASSERT_TRUE(PolledTablets().contains(bad_t1_.tablet_ids[0]));

  SetRefreshFails(false);
  ASSERT_NO_FATALS(CheckBadDatabaseHasCaughtUp(bad_t1_, 20));
}

// The CDC table of one database is renamed, and another table takes its name. A walsender would
// read that one, so the CDC safe time is held, also by a new master leader. With the name back
// where it was, the database goes on, and no change is missing.
TEST_F(CDCSDKCdcTableIsolationTest, CdcTableOfOneDatabaseIsReplaced) {
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  ASSERT_OK(bad_conn_->ExecuteFormat(
      "ALTER TABLE $0 RENAME TO original", master::kPgYbCdcChangesTableName));
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kHeld));
  ASSERT_OK(bad_conn_->ExecuteFormat(
      "CREATE TABLE $0 (LIKE original INCLUDING ALL)", master::kPgYbCdcChangesTableName));
  ASSERT_OK(InsertRows(*bad_conn_, "t1", 1, 10));
  ASSERT_NO_FATALS(CheckBadSafeTimeIsHeld());
  ASSERT_NOK(CreateSlotIn(kBadDatabase, "bad_slot_2"));
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("while_held"));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kHeld));
  ASSERT_OK(WaitForHealth(oid_, CdcTableDatabaseHealth::kOk));
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("after_restart"));
  ASSERT_NO_FATALS(CheckBadSafeTimeIsHeld());

  ASSERT_OK(bad_conn_->ExecuteFormat("DROP TABLE $0", master::kPgYbCdcChangesTableName));
  ASSERT_OK(bad_conn_->ExecuteFormat(
      "ALTER TABLE original RENAME TO $0", master::kPgYbCdcChangesTableName));
  ASSERT_NO_FATALS(CheckBadDatabaseHasCaughtUp(bad_t1_, 10));
}

// The last slot of a database that fails is dropped. The database gives up its tables, and is not
// taken to fail any more. It can have a slot again once the cause is gone.
TEST_F(CDCSDKCdcTableIsolationTest, DropLastSlotWhileRefreshFails) {
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  SetRefreshFails(true);
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kStale));
  ASSERT_OK(DropInactiveSlot(*bad_conn_, "bad_slot"));
  ASSERT_OK(WaitForHealth(bad_oid_, std::nullopt));
  ASSERT_OK(WaitForPollers(bad_t1_.tablet_ids, false /* polled */));

  SetRefreshFails(false);
  ASSERT_OK(CreateSlotIn(kBadDatabase, "bad_slot_2"));
  ASSERT_OK(InsertRows(*bad_conn_, "t1", 1, 10));
  ASSERT_NO_FATALS(CheckBadDatabaseHasCaughtUp(bad_t1_, 10));
}

// As above, with the CDC table of the database dropped, before and after a master becomes the
// leader.
TEST_F(CDCSDKCdcTableIsolationTest, DropLastSlotWithoutCdcTable) {
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  ASSERT_OK(bad_conn_->ExecuteFormat("DROP TABLE $0", master::kPgYbCdcChangesTableName));
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kHeld));
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("while_held"));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForHealth(bad_oid_, CdcTableDatabaseHealth::kHeld));
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("after_restart"));

  ASSERT_OK(DropInactiveSlot(*bad_conn_, "bad_slot"));
  ASSERT_OK(WaitForHealth(bad_oid_, std::nullopt));
  ASSERT_OK(WaitForPollers(bad_t1_.tablet_ids, false /* polled */));
}

// A pass of the CDC bg task is stuck in one database, with its lock. The other database gets a slot
// and a table meanwhile, and its CDC safe time moves. Whoever else wants the lock gives up at its
// own deadline, or gets it once it is free.
TEST_F(CDCSDKCdcTableIsolationTest, OneDatabaseIsLocked) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  const auto bad_namespace_id = GetPgsqlNamespaceId(bad_oid_);

  std::atomic<bool> is_locked{false};
  std::atomic<bool> unlock{false};
  TestThreadHolder thread_holder;
  SyncPointScope sync_point;
  sync_point->SetCallBack("CdcsdkManager::RefreshDatabase::Locked", [&](void* namespace_id) {
    if (*static_cast<NamespaceId*>(namespace_id) == bad_namespace_id) {
      is_locked = true;
      while (!unlock) {
        SleepFor(10ms);
      }
    }
  });
  sync_point->EnableProcessing();
  // Before the callbacks are cleared, which waits for the one that is running.
  auto unlock_at_exit = ScopeExit([&unlock] { unlock = true; });
  ASSERT_OK(LoggedWaitFor(
      [&] { return is_locked.load(); }, kTimeout, "Wait for the bad database to be locked"));

  std::atomic<bool> slot_created{false};
  thread_holder.AddThreadFunctor([this, &slot_created] {
    ASSERT_OK(CreateSlotIn(kBadDatabase, "bad_slot_2"));
    slot_created = true;
  });

  auto& catalog_manager = *ASSERT_RESULT(LeaderCatalogManager());
  const auto started_at = CoarseMonoClock::Now();
  const auto lock = catalog_manager.GetCdcsdkManagerImpl().LockDatabase(
      bad_namespace_id, started_at + 2s, catalog_manager.GetLeaderEpochInternal());
  ASSERT_NOK(lock);
  ASSERT_TRUE(lock.status().IsTimedOut()) << lock.status();
  // Not 2s: the wait is not measured with this clock.
  ASSERT_GE(CoarseMonoClock::Now(), started_at + 1s);
  ASSERT_LT(CoarseMonoClock::Now(), started_at + 10s * kTimeMultiplier);

  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("while_locked"));
  // The changes to the catalog are what the lock is needed for, and there is none here.
  ASSERT_RESULT(WaitForCdcSafeTime(0, bad_oid_, Now()));
  ASSERT_FALSE(slot_created);

  unlock = true;
  ASSERT_OK(LoggedWaitFor(
      [&] { return slot_created.load(); }, kTimeout, "Wait for the slot of the bad database"));
}

// The pollers of the sys catalog tablet on one tserver stop asking, while the tserver heartbeats.
// The master moves them to other tservers, and leaves the rest where they are.
TEST_F(CDCSDKCdcTableIsolationTest, SysCatalogPollerMovesWhenItsRequestsStop) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_sys_catalog_poller_request_timeout_ms) =
      5000 * kTimeMultiplier;
  ASSERT_NO_FATALS(SetUpTwoDatabases());
  const auto stream_id = ASSERT_RESULT(InternalStream())->StreamId();
  const auto bad_stream_id = ASSERT_RESULT(InternalStream(kBadDatabase))->StreamId();
  const auto before = ASSERT_RESULT(SysCatalogPollerUuid(stream_id));
  const auto stuck_ts_uuid = ASSERT_RESULT(SysCatalogPollerUuid(bad_stream_id));

  SyncPointScope sync_point;
  sync_point->SetCallBack("CdcTablePoller::PollSysCatalog", [&stuck_ts_uuid](void* arg) {
    auto& [ts_uuid, status] = *static_cast<std::pair<const std::string&, Status&>*>(arg);
    if (ts_uuid == stuck_ts_uuid) {
      status = STATUS(InternalError, "Stuck by the test");
    }
  });
  sync_point->EnableProcessing();

  for (const auto& [id, oid] : {std::pair(stream_id, oid_), std::pair(bad_stream_id, bad_oid_)}) {
    ASSERT_OK(LoggedWaitFor(
        [&, id = id]() -> Result<bool> {
          return VERIFY_RESULT(SysCatalogPollerUuid(id)) != stuck_ts_uuid;
        },
        kTimeout, Format("Wait for the sys catalog poller of stream $0 to move", id)));
    ASSERT_RESULT(WaitForCdcSafeTime(0, oid, Now()));
  }
  if (before != stuck_ts_uuid) {
    ASSERT_EQ(ASSERT_RESULT(SysCatalogPollerUuid(stream_id)), before);
  }
  ASSERT_NO_FATALS(CheckOtherDatabaseGoesOn("after_move"));
}

}  // namespace yb::cdc
