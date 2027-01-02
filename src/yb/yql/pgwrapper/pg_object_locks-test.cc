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

#include "yb/client/transaction.h"
#include "yb/client/transaction_pool.h"
#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/docdb/object_lock_shared_state_manager.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_local_lock_manager.h"
#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/mini_master.h"
#include "yb/master/object_lock_info_manager.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/monotime.h"
#include "yb/util/random_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/geo_transactions_test_base.h"
#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_bool(auto_create_local_transaction_tables);
DECLARE_bool(auto_promote_nonlocal_transactions_to_global);
DECLARE_bool(enable_object_lock_fastpath);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(enable_tablespace_based_transaction_placement);
DECLARE_bool(force_global_transactions);
DECLARE_bool(pg_client_use_shared_memory);
DECLARE_bool(report_ysql_ddl_txn_status_to_master);
DECLARE_bool(use_tablespace_based_transaction_placement);
DECLARE_bool(ysql_ddl_transaction_wait_for_ddl_verification);
DECLARE_bool(ysql_disable_index_backfill);
DECLARE_bool(ysql_enable_concurrent_ddl);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(ysql_yb_enable_colocated_tables_with_tablespaces);
DECLARE_bool(TEST_allow_wait_for_alter_table_to_finish);
DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_consider_all_local_transaction_tables_local);
DECLARE_bool(TEST_make_global_lock_release_async);
DECLARE_bool(TEST_perform_ignore_pg_is_region_local);
DECLARE_bool(TEST_track_last_transaction);
DECLARE_string(TEST_block_alter_table);

DECLARE_uint64(pg_client_session_expiration_ms);
DECLARE_uint64(pg_client_heartbeat_interval_ms);
DECLARE_uint64(refresh_waiter_timeout_ms);
DECLARE_uint64(transaction_heartbeat_usec);
DECLARE_int32(transaction_table_num_tablets);
DECLARE_uint64(master_ysql_operation_lease_ttl_ms);
DECLARE_bool(TEST_tserver_enable_ysql_lease_refresh);
DECLARE_int64(olm_poll_interval_ms);
DECLARE_string(vmodule);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_catalog_preload_additional_tables);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_int32(pg_client_extra_timeout_ms);
DECLARE_int32(ysql_client_read_write_timeout_ms);
DECLARE_int32(ysql_tablespace_info_refresh_secs);
DECLARE_bool(TEST_olm_serve_redundant_lock);
DECLARE_uint64(TEST_delay_release_locks_ms);
DECLARE_double(TEST_inject_read_restart_with_probability);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_uint32(ysql_max_invalidation_message_queue_size);
DECLARE_bool(TEST_pause_session_lock_before_release);
DECLARE_bool(TEST_pause_session_lock_after_release);

METRIC_DECLARE_counter(object_locking_lock_acquires);
METRIC_DECLARE_counter(object_locking_lock_releases);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_pg_acquires);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_pg_releases);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_tserver_acquires);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_tserver_releases);

using namespace std::literals;

namespace yb::pgwrapper {

constexpr uint64_t kDefaultMasterYSQLLeaseTTLMilli = 5 * 1000;
constexpr uint64_t kDefaultYSQLLeaseRefreshIntervalMilli = 500;
constexpr uint64_t kDefaultLockManagerPollIntervalMs = 100;

class PgObjectLocksTestRF1 : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vmodule) = "libpq_utils=1";
    // Set reasonable high poll interavl to disable polling in tests., would help catch issues
    // with signaling logic if any.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_olm_poll_interval_ms) = 1000000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ysql_operation_lease_ttl_ms) =
        kDefaultMasterYSQLLeaseTTLMilli;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_enable_ysql_lease_refresh) =
        kDefaultYSQLLeaseRefreshIntervalMilli;
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_check_broadcast_address) = false;  // GH #26281
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    PgMiniTestBase::SetUp();
    // The tests assert absolute object lock counts.
    ASSERT_OK(WaitForListenNotifyBootstrap());
    Init();
  }

  void Init() {
    ts_lock_manager_ = cluster_->mini_tablet_server(0)->server()->ts_local_lock_manager();
    master_lock_manager_ = cluster_->mini_master()
                               ->master()
                               ->catalog_manager_impl()
                               ->object_lock_info_manager()
                               ->TEST_ts_local_lock_manager();
  }

  size_t NumTabletServers() override {
    return 1;
  }

  size_t NumGrantedLocks() const {
    return ts_lock_manager_->TEST_GrantedLocksSize();
  }

  size_t NumWaitingLocks() const {
    return ts_lock_manager_->TEST_WaitingLocksSize();
  }

  size_t NumGrantedLocksOnMaster() const {
    return master_lock_manager_->TEST_GrantedLocksSize();
  }

  size_t NumWaitingLocksOnMaster() const {
    return master_lock_manager_->TEST_WaitingLocksSize();
  }

  Status AssertNumLocks(size_t granted_locks, size_t waiting_locks) {
    SCHECK_EQ(NumGrantedLocks(), granted_locks, IllegalState,
              Format("Found num granted locks != Expected num granted locks"));
    SCHECK_EQ(NumWaitingLocks(), waiting_locks, IllegalState,
              Format("Found num waiting locks != Expected num waiting locks"));
    return Status::OK();
  }

  void CreateTestTable() {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  void TestAllBlockingPairs(bool test_pg_locks) {
    static const std::vector<std::pair<std::string, std::string>> kBlockingPairs = {
      {"ACCESS EXCLUSIVE", "ACCESS SHARE"},
      {"ACCESS EXCLUSIVE", "ROW SHARE"},
      {"ACCESS EXCLUSIVE", "ROW EXCLUSIVE"},
      {"ACCESS EXCLUSIVE", "SHARE UPDATE EXCLUSIVE"},
      {"ACCESS EXCLUSIVE", "SHARE"},
      {"ACCESS EXCLUSIVE", "SHARE ROW EXCLUSIVE"},
      {"ACCESS EXCLUSIVE", "EXCLUSIVE"},
      {"ACCESS EXCLUSIVE", "ACCESS EXCLUSIVE"},
      {"EXCLUSIVE", "ROW SHARE"},
      {"EXCLUSIVE", "ROW EXCLUSIVE"},
      {"EXCLUSIVE", "SHARE UPDATE EXCLUSIVE"},
      {"EXCLUSIVE", "SHARE"},
      {"EXCLUSIVE", "SHARE ROW EXCLUSIVE"},
      {"EXCLUSIVE", "EXCLUSIVE"},
      {"SHARE ROW EXCLUSIVE", "ROW EXCLUSIVE"},
      {"SHARE ROW EXCLUSIVE", "SHARE UPDATE EXCLUSIVE"},
      {"SHARE ROW EXCLUSIVE", "SHARE"},
      {"SHARE ROW EXCLUSIVE", "SHARE ROW EXCLUSIVE"},
      {"SHARE", "ROW EXCLUSIVE"},
      {"SHARE", "SHARE UPDATE EXCLUSIVE"},
      {"SHARE UPDATE EXCLUSIVE", "SHARE UPDATE EXCLUSIVE"},
    };

    CreateTestTable();
    auto conn1 = ASSERT_RESULT(Connect());
    ASSERT_OK(conn1.ExecuteFormat("SET yb_locks_min_txn_age='0s'"));
    auto conn2 = ASSERT_RESULT(Connect());
    ASSERT_OK(conn2.ExecuteFormat("SET yb_locks_min_txn_age='0s'"));
    for (const auto& lock_types : kBlockingPairs) {
      VerifyBlockingBehavior(conn1, conn2, lock_types.first, lock_types.second, test_pg_locks);
      VerifyBlockingBehavior(conn1, conn2, lock_types.second, lock_types.first, test_pg_locks);
    }
  }

  std::string ToMode(const std::string& table_lock_type_str) {
    static const std::map<std::string, std::string> kLockModeMap = {
      {"ACCESS SHARE", "AccessShareLock"},
      {"ROW SHARE", "RowShareLock"},
      {"ROW EXCLUSIVE", "RowExclusiveLock"},
      {"SHARE UPDATE EXCLUSIVE", "ShareUpdateExclusiveLock"},
      {"SHARE", "ShareLock"},
      {"SHARE ROW EXCLUSIVE", "ShareRowExclusiveLock"},
      {"EXCLUSIVE", "ExclusiveLock"},
      {"ACCESS EXCLUSIVE", "AccessExclusiveLock"}
    };
    auto mode_it = kLockModeMap.find(table_lock_type_str);
    if (mode_it == kLockModeMap.end()) {
      return "UnknownLockMode";
    }
    return mode_it->second;
  }

  void VerifyBlockingBehavior(
      PGConn& conn1, PGConn& conn2, const std::string& holder_lock_type,
      const std::string& waiter_lock_type, bool test_pg_locks) {
    google::SetVLOGLevel("object_lock*", 1);
    LOG(INFO) << "Checking blocking behavior: " << holder_lock_type << " and " << waiter_lock_type;
    static const std::string lock_query = "LOCK TABLE test IN $0 MODE";
    ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn1.ExecuteFormat(lock_query, holder_lock_type));

    auto log_waiter = StringWaiterLogSink("added to wait-queue on");
    auto conn2_lock_future = std::async(std::launch::async, [&]() -> Status {
      RETURN_NOT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
      RETURN_NOT_OK(conn2.ExecuteFormat(lock_query, waiter_lock_type));

      if (test_pg_locks) {
        SleepFor(500ms * kTimeMultiplier);
        auto granted_lock_mode = VERIFY_RESULT(conn2.FetchRow<std::string>(
            "SELECT mode FROM pg_locks WHERE granted = true AND relation = 'test'::regclass"));
        // The waiter should have acquired the lock at this point.
        SCHECK_EQ(granted_lock_mode, ToMode(waiter_lock_type),
            IllegalState, "Expected the waiter to be unblocked");
      }

      RETURN_NOT_OK(conn2.Execute("INSERT INTO test (k, v) VALUES (11, 1)"));
      RETURN_NOT_OK(conn2.CommitTransaction());
      return Status::OK();
    });
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));

    if (test_pg_locks) {
      SleepFor(500ms * kTimeMultiplier);
      auto granted_lock_mode = ASSERT_RESULT(conn1.FetchRow<std::string>(
          "SELECT mode FROM pg_locks WHERE granted = true AND relation = 'test'::regclass"));
      ASSERT_EQ(granted_lock_mode, ToMode(holder_lock_type));
      auto waiting_lock_mode = ASSERT_RESULT(conn1.FetchRow<std::string>(
          "SELECT mode FROM pg_locks WHERE granted = false AND relation = 'test'::regclass"));
      ASSERT_EQ(waiting_lock_mode, ToMode(waiter_lock_type));
    }

    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test WHERE v = 1")), 0);

    // After conn1 releases the lock, conn2 should be able to acquire it.
    ASSERT_OK(conn1.CommitTransaction());
    ASSERT_OK(conn2_lock_future.get());
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test WHERE v = 1")), 1);
    ASSERT_OK(conn2.Execute("DELETE FROM test WHERE v = 1"));
  }

  tserver::TSLocalLockManagerPtr ts_lock_manager_;
  tserver::TSLocalLockManagerPtr master_lock_manager_;
};

TEST_F(PgObjectLocksTestRF1, TestLockTuple) {
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute(
      "CREATE OR REPLACE FUNCTION add1(integer, integer) RETURNS integer "
      "AS 'select $1 + $2 + 2;' LANGUAGE SQL IMMUTABLE RETURNS NULL ON NULL INPUT"));

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("ALTER FUNCTION add1(int, int) OWNER TO postgres"));

  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn.Execute("ALTER FUNCTION add1(int, int) OWNER TO postgres"));
    RETURN_NOT_OK(conn.CommitTransaction());
    return Status::OK();
  });

  EXPECT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1 || NumWaitingLocksOnMaster() >= 1;
  }, 5s * kTimeMultiplier, "Timed out waiting for num waiting locks >= 1"));
  ASSERT_OK(conn.RollbackTransaction());
  ASSERT_OK(status_future.get());
}

TEST_F(PgObjectLocksTestRF1, TestSanity) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));

  // A DDL shouldn't leave behind any locks on the local TS (since it is RF1).
  ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));

  // An auto commit distributed transaction shouldn't leave behind any locks.
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));

  // A fast-path transaction shouldn't leave behing any locks.
  ASSERT_OK(conn.Execute("UPDATE test SET v=1 where k=1"));
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));

  // A read-only transaction shouldn't leave behind any locks.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Fetch("SELECT * FROM test"));
  ASSERT_GE(NumGrantedLocks(), 1);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));

  // An explicit distributed transaction shouldn't leave behind any locks.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("UPDATE test SET v=v+1 WHERE k>=1"));
  ASSERT_GE(NumGrantedLocks(), 1);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));
}

// DML on a temp table must not take global object locks. Temp tables are PG heap relations, so
// INSERT ... ON CONFLICT takes a speculative insertion lock per new key, and GIN pending list
// cleanup takes a page lock. Both are in ExclusiveLock mode and used to be sent to the master as
// global object locks (GH #36323).
TEST_F(PgObjectLocksTestRF1, TempTableDmlTakesNoGlobalLocks) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE t (k INT PRIMARY KEY, v INT, a INT[])"));
  ASSERT_OK(conn.Execute("CREATE INDEX ON t USING gin (a)"));
  ASSERT_OK(WaitFor(
      [this] { return NumGrantedLocksOnMaster() == 0; }, 5s * kTimeMultiplier,
      "Wait for the DDLs to release their global locks"));

  // Keep the transaction open: a global lock would stay granted on the master until commit.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t SELECT g, 0, ARRAY[g] FROM generate_series(1, 10) g "
      "ON CONFLICT (k) DO UPDATE SET v = t.v + 1"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0) ON CONFLICT (k) DO UPDATE SET v = t.v + 1"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (11, 0) ON CONFLICT (k) DO NOTHING"));
  ASSERT_OK(conn.Fetch("SELECT gin_clean_pending_list('t_a_idx'::regclass)"));
  ASSERT_EQ(NumGrantedLocksOnMaster(), 0);
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 11);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT sum(v) FROM t")), 1);
}

// COPY into a temp table extends its free space map, and fsm_extend takes a relation extension
// lock even on temp relations. It used to be sent to the master as a global ExclusiveLock on the
// relation's own lock ID.
TEST_F(PgObjectLocksTestRF1, TempTableCopyTakesNoGlobalLocks) {
  const auto in_file = GetTestPath("copy_in.csv");
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "COPY (SELECT g, 0 FROM generate_series(1, 2000) g) TO '$0' CSV", in_file));
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(WaitFor(
      [this] { return NumGrantedLocksOnMaster() == 0; }, 5s * kTimeMultiplier,
      "Wait for the DDLs to release their global locks"));

  // Keep the transaction open: a global lock would stay granted on the master until commit.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("COPY t FROM '$0' CSV", in_file));
  ASSERT_EQ(NumGrantedLocksOnMaster(), 0);
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 2000);
}

TEST_F(PgObjectLocksTestRF1, TestWaitingOnConflictingLocks) {
  CreateTestTable();

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Fetch("SELECT * FROM test"));

  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("ALTER TABLE test ADD COLUMN v1 INT"));
    return Status::OK();
  });

  EXPECT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1;
  }, 5s * kTimeMultiplier, "Timed out waiting for num waiting locks == 1"));
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(status_future.get());
  ASSERT_OK(AssertNumLocks(0 /* granted locks*/, 0 /* waiting locks */));
}

class PgObjectLocksImplicitTablegroupTest : public PgObjectLocksTestRF1 {
 protected:
  void SetUp() override {
    PgObjectLocksTestRF1::SetUp();
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLESPACE ts LOCATION '/data'"));
    ASSERT_OK(conn.Execute("CREATE TABLESPACE ts2 LOCATION '/data'"));
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", kDbName));
  }

  std::string CreateTableStmt(const std::string& table, bool in_tablespace = true) {
    return Format(
        "CREATE TABLE $0 (k INT PRIMARY KEY)$1", table, in_tablespace ? " TABLESPACE ts" : "");
  }

  Status WaitForLockWaiter() {
    return WaitFor([&]() {
      return NumWaitingLocks() >= 1 || NumWaitingLocksOnMaster() >= 1;
    }, 10s * kTimeMultiplier, "Timed out waiting for a lock waiter");
  }

  void CheckUsableInSingleTablegroup(PGConn& conn, const std::string& table) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 1);
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(Format("SELECT COUNT(*) FROM $0", table))), 1);
  }

  void TestConcurrentFirstCreates(bool in_tablespace) {
    auto first = ASSERT_RESULT(ConnectToDB(kDbName));
    auto second = ASSERT_RESULT(ConnectToDB(kDbName));

    ASSERT_OK(first.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(first.Execute(CreateTableStmt("t1", in_tablespace)));
    auto create_future = std::async(std::launch::async, [&]() {
      return second.Execute(CreateTableStmt("t2", in_tablespace));
    });
    ASSERT_OK(WaitForLockWaiter());
    ASSERT_OK(first.CommitTransaction());
    ASSERT_OK(create_future.get());

    ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(first, "t1"));
    ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(second, "t2"));
  }

  Result<std::string> TablegroupOf(PGConn& conn, const std::string& table) {
    return conn.FetchRow<std::string>(Format(
        "SELECT grpname FROM pg_yb_tablegroup WHERE oid = "
        "(SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass))", table));
  }

  Result<std::string> TablespaceOf(PGConn& conn, const std::string& table) {
    return conn.FetchRow<std::string>(Format(
        "SELECT COALESCE(s.spcname, 'pg_default') FROM pg_class c "
        "LEFT JOIN pg_tablespace s ON s.oid = c.reltablespace WHERE c.oid = '$0'::regclass",
        table));
  }

  Status SetColocatedTablesWithTablespaces(PGConn& conn, bool enabled) {
    RETURN_NOT_OK(SET_FLAG(ysql_yb_enable_colocated_tables_with_tablespaces, enabled));
    return WaitFor([&]() -> Result<bool> {
      return VERIFY_RESULT(conn.FetchRow<std::string>(
          "SHOW yb_enable_colocated_tables_with_tablespaces")) == (enabled ? "on" : "off");
    }, 10s * kTimeMultiplier, "Timed out waiting for the setting to reach postgres");
  }

  static constexpr auto kDbName = "colo";
  static constexpr auto kMoveTablegroupStmt =
      "ALTER TABLE ALL IN TABLESPACE ts SET TABLESPACE ts2 CASCADE";
  static constexpr auto kCreateInTargetTablespaceStmt =
      "CREATE TABLE t2 (k INT PRIMARY KEY) TABLESPACE ts2";
};

TEST_F(PgObjectLocksImplicitTablegroupTest, DropOfLastTableWaitsForCreate) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto dropper = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t1")));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(CreateTableStmt("t2")));
  auto drop_future = std::async(std::launch::async, [&]() {
    return dropper.Execute("DROP TABLE t1");
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(creator.CommitTransaction());
  ASSERT_OK(drop_future.get());

  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t2"));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, CreateWaitsForDropOfLastTable) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto dropper = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t1")));

  ASSERT_OK(dropper.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(dropper.Execute("DROP TABLE t1"));
  auto create_future = std::async(std::launch::async, [&]() {
    return creator.Execute(CreateTableStmt("t2"));
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(dropper.CommitTransaction());
  ASSERT_OK(create_future.get());

  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t2"));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, DropOfLastTableProceedsAfterCreateRollsBack) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto dropper = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t1")));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(CreateTableStmt("t2")));
  auto drop_future = std::async(std::launch::async, [&]() {
    return dropper.Execute("DROP TABLE t1");
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(creator.RollbackTransaction());
  ASSERT_OK(drop_future.get());

  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 0);
  ASSERT_OK(creator.Execute(CreateTableStmt("t3")));
  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t3"));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, CreateIndexWaitsForDropOfLastIndex) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto dropper = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t1", false /* in_tablespace */)));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t2", false /* in_tablespace */)));
  ASSERT_OK(dropper.Execute("CREATE INDEX i1 ON t1 (k) TABLESPACE ts"));

  ASSERT_OK(dropper.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(dropper.Execute("DROP INDEX i1"));
  auto create_future = std::async(std::launch::async, [&]() {
    return creator.Execute("CREATE INDEX i2 ON t2 (k) TABLESPACE ts");
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(dropper.CommitTransaction());
  ASSERT_OK(create_future.get());

  // The default tablegroup, and a new one for the tablespace.
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 2);
  ASSERT_OK(creator.Execute("INSERT INTO t2 VALUES (1)"));
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM t2")), 1);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, ConcurrentDropsOfLastTablesDropTablegroup) {
  auto first = ASSERT_RESULT(ConnectToDB(kDbName));
  auto second = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(first.Execute(CreateTableStmt("t1")));
  ASSERT_OK(first.Execute(CreateTableStmt("t2")));

  ASSERT_OK(first.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(first.Execute("DROP TABLE t1"));
  auto drop_future = std::async(std::launch::async, [&]() {
    return second.Execute("DROP TABLE t2");
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(first.CommitTransaction());
  ASSERT_OK(drop_future.get());

  ASSERT_EQ(ASSERT_RESULT(first.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 0);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, ConcurrentFirstCreatesShareDefaultTablegroup) {
  ASSERT_NO_FATALS(TestConcurrentFirstCreates(false /* in_tablespace */));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, ConcurrentFirstCreatesShareTablespaceTablegroup) {
  ASSERT_NO_FATALS(TestConcurrentFirstCreates(true /* in_tablespace */));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, EmptyDefaultTablegroupIsKept) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto dropper = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(dropper.Execute(CreateTableStmt("t1", false /* in_tablespace */)));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(CreateTableStmt("t2", false /* in_tablespace */)));
  ASSERT_OK(dropper.Execute("DROP TABLE t1"));
  ASSERT_OK(creator.CommitTransaction());
  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t2"));

  ASSERT_OK(dropper.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(dropper.Execute("DROP TABLE t2"));
  ASSERT_OK(creator.Execute(CreateTableStmt("t3", false /* in_tablespace */)));
  ASSERT_OK(dropper.CommitTransaction());
  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t3"));

  ASSERT_OK(creator.Execute("DROP TABLE t3"));
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_tablegroup WHERE grpname = 'default'")), 1);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, DefaultTablegroupInTablespaceIsKept) {
  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  // While the feature is off, the first table puts the default tablegroup in its tablespace.
  ASSERT_OK(SetColocatedTablesWithTablespaces(conn, false));
  ASSERT_OK(conn.Execute(CreateTableStmt("t1")));
  ASSERT_OK(SetColocatedTablesWithTablespaces(conn, true));
  ASSERT_OK(conn.Execute("DROP TABLE t1"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_tablegroup "
      "WHERE grpname = 'default' AND grptablespace != 0")), 1);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveOfTablegroupWaitsForCreate) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(mover.Execute(CreateTableStmt("t1")));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(CreateTableStmt("t2")));
  auto move_future = std::async(std::launch::async, [&]() {
    return mover.Execute(kMoveTablegroupStmt);
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(creator.CommitTransaction());
  ASSERT_OK(move_future.get());

  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(creator, "t2")), "ts2");
  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t2"));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, CreateWaitsForMoveOfTablegroup) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(mover.Execute(CreateTableStmt("t1")));

  ASSERT_OK(mover.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(mover.Execute(kMoveTablegroupStmt));
  auto create_future = std::async(std::launch::async, [&]() {
    return creator.Execute(CreateTableStmt("t2"));
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(mover.CommitTransaction());
  ASSERT_OK(create_future.get());

  // The tablegroup of t1 left ts, so t2 is in a new one.
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(creator, "t1")), "ts2");
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(creator, "t2")), "ts");
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 2);
  ASSERT_OK(creator.Execute("INSERT INTO t2 VALUES (1)"));
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM t2")), 1);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, FirstCreateInTargetTablespaceWaitsForMoveOfTablegroup) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(mover.Execute(CreateTableStmt("t1")));

  ASSERT_OK(mover.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(mover.Execute(kMoveTablegroupStmt));
  auto create_future = std::async(std::launch::async, [&]() {
    return creator.Execute(kCreateInTargetTablespaceStmt);
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(mover.CommitTransaction());
  ASSERT_OK(create_future.get());

  ASSERT_NO_FATALS(CheckUsableInSingleTablegroup(creator, "t2"));
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveOfTablegroupWaitsForFirstCreateInTargetTablespace) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(mover.Execute(CreateTableStmt("t1")));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(kCreateInTargetTablespaceStmt));
  auto move_future = std::async(std::launch::async, [&]() {
    return mover.Execute(kMoveTablegroupStmt);
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(creator.CommitTransaction());
  ASSERT_NOK_STR_CONTAINS(move_future.get(), "as it contains existing colocated relation");

  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(creator, "t1")), "ts");
  ASSERT_EQ(ASSERT_RESULT(creator.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 2);
}

TEST_F(PgObjectLocksImplicitTablegroupTest, CreateDoesNotWaitForMoveByNonOwner) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(creator.Execute(CreateTableStmt("t1")));
  ASSERT_OK(creator.Execute("CREATE ROLE non_owner"));
  ASSERT_OK(creator.Execute("GRANT CREATE ON TABLESPACE ts2 TO non_owner"));

  ASSERT_OK(mover.Execute("SET ROLE non_owner"));
  ASSERT_OK(mover.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(mover.Execute(
      "ALTER TABLE ALL IN TABLESPACE ts OWNED BY non_owner SET TABLESPACE ts2 CASCADE"));
  auto create_future = std::async(std::launch::async, [&]() {
    return creator.Execute(CreateTableStmt("t2"));
  });
  const auto create_status = create_future.wait_for(10s * kTimeMultiplier);
  ASSERT_OK(mover.CommitTransaction());
  ASSERT_EQ(create_status, std::future_status::ready);
  ASSERT_OK(create_future.get());
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveOfTablegroupByOwnerWaitsForCreate) {
  auto creator = ASSERT_RESULT(ConnectToDB(kDbName));
  auto mover = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(creator.Execute("CREATE ROLE owner"));
  ASSERT_OK(creator.Execute("GRANT CREATE ON SCHEMA public TO owner"));
  ASSERT_OK(creator.Execute("GRANT CREATE ON TABLESPACE ts, ts2 TO owner"));
  ASSERT_OK(creator.Execute("SET ROLE owner"));
  ASSERT_OK(mover.Execute("SET ROLE owner"));
  ASSERT_OK(mover.Execute(CreateTableStmt("t1")));

  ASSERT_OK(creator.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(creator.Execute(CreateTableStmt("t2")));
  auto move_future = std::async(std::launch::async, [&]() {
    return mover.Execute(kMoveTablegroupStmt);
  });
  ASSERT_OK(WaitForLockWaiter());
  ASSERT_OK(creator.CommitTransaction());
  ASSERT_OK(move_future.get());

  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(creator, "t2")), "ts2");
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveOfDefaultTablegroupIsRefused) {
  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(conn.Execute(CreateTableStmt("t1", false /* in_tablespace */)));
  ASSERT_OK(conn.Execute("CREATE ROLE owner"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 OWNER TO owner"));

  for (const auto* stmt : {
      "ALTER TABLE ALL IN TABLESPACE pg_default COLOCATED WITH t1 SET TABLESPACE ts CASCADE",
      "ALTER TABLE ALL IN TABLESPACE pg_default OWNED BY owner SET TABLESPACE ts CASCADE",
      "ALTER TABLE ALL IN TABLESPACE pg_default OWNED BY owner SET TABLESPACE ts"}) {
    SCOPED_TRACE(stmt);
    ASSERT_NOK_STR_CONTAINS(conn.Execute(stmt), "cannot move the default tablegroup");
  }
  ASSERT_EQ(ASSERT_RESULT(TablegroupOf(conn, "t1")), "default");
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(conn, "t1")), "pg_default");
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveToDefaultTablespaceIsRefused) {
  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  ASSERT_OK(conn.Execute(CreateTableStmt("t1")));

  ASSERT_NOK_STR_CONTAINS(
      conn.Execute("ALTER TABLE ALL IN TABLESPACE ts SET TABLESPACE pg_default CASCADE"),
      "cannot move colocated relations to the database default tablespace");
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(conn, "t1")), "ts");
}

TEST_F(PgObjectLocksImplicitTablegroupTest, MoveSeesDefaultTablegroupInTablespace) {
  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  // While the feature is off, the first table puts the default tablegroup in its tablespace.
  ASSERT_OK(SetColocatedTablesWithTablespaces(conn, false));
  ASSERT_OK(conn.Execute(CreateTableStmt("t1")));
  ASSERT_OK(SetColocatedTablesWithTablespaces(conn, true));

  ASSERT_NOK_STR_CONTAINS(conn.Execute(kMoveTablegroupStmt), "cannot move the default tablegroup");
  ASSERT_OK(conn.Execute(kCreateInTargetTablespaceStmt));
  ASSERT_NOK_STR_CONTAINS(
      conn.Execute("ALTER TABLE ALL IN TABLESPACE ts2 SET TABLESPACE ts CASCADE"),
      "as it contains existing colocated relation");
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(conn, "t1")), "ts");
  ASSERT_EQ(ASSERT_RESULT(TablespaceOf(conn, "t2")), "ts2");
}

// ALTER ... ALL IN TABLESPACE collects the pg_class rows of the tablespace and locks each relation
// as it goes. While it waits on the lock of an earlier relation, another session can drop a later
// one; once the move resumes it must skip the dropped relation rather than crash on it (#40460).
TEST_F(PgObjectLocksTestRF1, MoveAllInTablespaceSkipsConcurrentlyDroppedIndex) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLESPACE ts LOCATION '/data'"));
  ASSERT_OK(conn.Execute("CREATE TABLESPACE ts2 LOCATION '/data'"));
  // t1 is created first so that the move reaches it, and blocks, before it reaches t2_v_idx.
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (k INT PRIMARY KEY) TABLESPACE ts"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (k INT PRIMARY KEY, v INT) TABLESPACE ts"));
  ASSERT_OK(conn.Execute("CREATE INDEX t2_v_idx ON t2 (v) TABLESPACE ts"));

  auto holder = ASSERT_RESULT(Connect());
  auto mover = ASSERT_RESULT(Connect());
  auto dropper = ASSERT_RESULT(Connect());

  ASSERT_OK(holder.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(holder.Fetch("SELECT * FROM t1"));
  auto move_future = std::async(std::launch::async, [&]() {
    return mover.Execute("ALTER TABLE ALL IN TABLESPACE ts SET TABLESPACE ts2");
  });
  ASSERT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1 || NumWaitingLocksOnMaster() >= 1;
  }, 10s * kTimeMultiplier, "Timed out waiting for the move to wait on t1"));

  ASSERT_OK(dropper.Execute("DROP INDEX t2_v_idx"));
  ASSERT_OK(holder.CommitTransaction());
  ASSERT_OK(move_future.get());

  auto checker = ASSERT_RESULT(Connect());
  for (const auto* table : {"t1", "t2"}) {
    ASSERT_EQ(ASSERT_RESULT(checker.FetchRow<std::string>(Format(
        "SELECT s.spcname FROM pg_class c JOIN pg_tablespace s ON s.oid = c.reltablespace "
        "WHERE c.oid = '$0'::regclass", table))), "ts2");
  }
}

// A DDL blocked on a conflicting object lock used to fail with a transport timeout naming neither
// the lock nor the holder. This only happens with lock_timeout at its default of 0; setting it arms
// postgres' timer, which already reports the conflict correctly, so the test shortens the fallback
// deadline instead.
class PgObjectLocksTestShortDeadline : public PgObjectLocksTestRF1 {
 protected:
  // Reproducing the field failure needs the shared memory exchange, off by default on macOS.
  void BeforePgProcessStart() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = true;
  }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_client_read_write_timeout_ms) = 1000;
    PgObjectLocksTestRF1::SetUp();
  }
};

TEST_F_EX(PgObjectLocksTestRF1, DdlBlockedOnObjectLockReportsLockConflict,
          PgObjectLocksTestShortDeadline) {
  CreateTestTable();

  auto blocker = ASSERT_RESULT(Connect());
  ASSERT_OK(blocker.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(blocker.Execute("LOCK TABLE test IN SHARE UPDATE EXCLUSIVE MODE"));

  auto conn = ASSERT_RESULT(Connect());
  // Setting lock_timeout would arm postgres' timer directly and hide the bug.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SHOW lock_timeout")), "0");

  const auto start = MonoTime::Now();
  const auto status = conn.Execute("DROP TABLE test");
  const auto elapsed = MonoTime::Now() - start;
  LOG(INFO) << "DROP TABLE returned after " << elapsed << ": " << status;

  ASSERT_NOK(status);
  ASSERT_LT(elapsed, MonoDelta::FromSeconds(60) * kTimeMultiplier);
  ASSERT_STR_CONTAINS(
      status.ToString(), "canceling statement due to lock timeout (pgsql error 55P03)");

  ASSERT_OK(blocker.CommitTransaction());
}

TEST_F(PgObjectLocksTestRF1, VerifyTableLockBlockingBehavior) {
  TestAllBlockingPairs(/*test_pg_locks=*/false);
}

TEST_F(PgObjectLocksTestRF1, TestPgLocks) {
  TestAllBlockingPairs(/*test_pg_locks=*/true);
}

// Verifies that when an object lock request waits on a
// conflicting granted object lock, pg_locks surfaces the blocking
// transaction id via ybdetails->'blocked_by' for the waiting object lock.
// See issue: https://github.com/yugabyte/yugabyte-db/issues/27398

// Two compatible holders (ROW EXCLUSIVE) block one ACCESS EXCLUSIVE waiter, so blocked_by must
// list more than one transaction id.
TEST_F(PgObjectLocksTestRF1, TestPgLocksBlockedByMultipleTransactions) {
  CreateTestTable();

  auto blocker1_conn = ASSERT_RESULT(Connect());
  auto blocker2_conn = ASSERT_RESULT(Connect());
  auto observer_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(observer_conn.Execute("SET yb_locks_min_txn_age='0s'"));
  // Ensure both blockers and the waiter can appear together in pg_locks.
  ASSERT_OK(observer_conn.Execute("SET yb_locks_max_transactions=16"));

  // ROW EXCLUSIVE locks do not conflict with each other, so both holders are granted.
  ASSERT_OK(blocker1_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(blocker1_conn.Execute("INSERT INTO test VALUES (100, 100)"));
  ASSERT_OK(blocker2_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(blocker2_conn.Execute("INSERT INTO test VALUES (101, 101)"));

  // ACCESS EXCLUSIVE conflicts with both ROW EXCLUSIVE holders and must wait on both.
  auto waiter_future = std::async(std::launch::async, [&]() -> Status {
    auto waiter_conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(waiter_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(waiter_conn.Execute("ALTER TABLE test ADD COLUMN v1 INT"));
    return waiter_conn.CommitTransaction();
  });
  ASSERT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1;
  }, 15s * kTimeMultiplier, "Timed out waiting for the ALTER to enqueue a waiting object lock"));

  std::string blocked_by;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    const auto dump = VERIFY_RESULT(observer_conn.FetchAllAsString(
        "SELECT granted, mode, ybdetails->>'transactionid' AS txn,"
        " (ybdetails->'blocked_by')::text AS blocked_by FROM pg_locks"
        " WHERE relation = 'test'::regclass AND locktype = 'relation' ORDER BY granted, mode"));
    LOG(INFO) << "object locks on test:\n" << dump;
    // Require at least two blocker txn ids, both matching the granted RowExclusiveLock holders.
    // The check and the blocked_by value must come from one query: separate round trips see
    // different pg_locks snapshots, so the value could still be empty on the iteration where
    // the check first passes. MATERIALIZED keeps the correlated subquery on the same snapshot.
    blocked_by = VERIFY_RESULT(observer_conn.FetchRow<std::string>(
        "WITH locks AS MATERIALIZED ("
        "  SELECT granted, mode, ybdetails FROM pg_locks"
        "  WHERE relation = 'test'::regclass AND locktype = 'relation')"
        "SELECT COALESCE("
        "  (SELECT w.ybdetails->'blocked_by' FROM locks w"
        "   WHERE NOT w.granted AND w.mode = 'AccessExclusiveLock'"
        "     AND w.ybdetails->'blocked_by' IS NOT NULL"
        "     AND jsonb_array_length(w.ybdetails->'blocked_by') >= 2"
        "     AND (SELECT count(DISTINCT g.ybdetails->>'transactionid')"
        "          FROM locks g"
        "          WHERE g.granted AND g.mode = 'RowExclusiveLock'"
        "            AND g.ybdetails->>'transactionid' IS NOT NULL"
        "            AND w.ybdetails->'blocked_by' @> to_jsonb(g.ybdetails->>'transactionid')"
        "         ) >= 2"
        "   LIMIT 1), '[]'::jsonb)::text"));
    return blocked_by != "[]" && !blocked_by.empty();
  }, 30s * kTimeMultiplier,
     "Timed out waiting for blocked_by to list multiple blocking transactions"));

  EXPECT_NE(blocked_by, "[]") << "blocked_by was empty";
  LOG(INFO) << "blocked_by with multiple transactions: " << blocked_by;

  // Both blockers must be released before the ACCESS EXCLUSIVE waiter can proceed.
  ASSERT_OK(blocker1_conn.CommitTransaction());
  ASSERT_OK(blocker2_conn.CommitTransaction());
  ASSERT_OK(waiter_future.get());
}

class PgObjectLocksTestRF1Deadlock : public PgObjectLocksTestRF1 {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) = kRefreshWaiterTimeoutMs;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_refresh_waiter_timeout_ms) = kRefreshWaiterTimeoutMs;
    PgObjectLocksTestRF1::SetUp();
  }

 private:
  uint32_t kRefreshWaiterTimeoutMs = 10000 * kTimeMultiplier;
};

TEST_F(PgObjectLocksTestRF1Deadlock, YB_DISABLE_TEST_IN_SANITIZERS(TestDeadlockSimple)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_olm_poll_interval_ms) = kDefaultLockManagerPollIntervalMs * 10;
  ASSERT_OK(cluster_->RestartSync());
  Init();

  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT)"));
  ASSERT_OK(conn1.Execute("BEGIN"));
  ASSERT_OK(conn1.Execute("LOCK TABLE test IN ACCESS SHARE MODE"));

  ASSERT_OK(conn2.Execute("BEGIN;"));
  auto status_future_1 = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Execute("LOCK TABLE test IN ACCESS EXCLUSIVE MODE"));
    return Status::OK();
  });
  ASSERT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1;
  }, 5s * kTimeMultiplier, "Timed out waiting for num waiting locks to be >= 1"));
  auto status_future_2 = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn1.Execute("LOCK TABLE test IN ACCESS EXCLUSIVE MODE"));
    return Status::OK();
  });
  // The deadlock detector aborts exactly one of the two lock requests. The aborted transaction,
  // however, retains the locks it acquired in earlier statements (e.g. conn1's ACCESS SHARE) until
  // it is rolled back, matching PostgreSQL semantics where a failed statement leaves the
  // transaction aborted but holding its locks. Hence the surviving request cannot make progress
  // until the aborted transaction is rolled back. Roll back each transaction as soon as its request
  // aborts so the survivor is unblocked.
  std::optional<Status> s1, s2;
  ASSERT_OK(WaitFor(
      [&]() {
        if (!s1 && status_future_1.wait_for(0s) == std::future_status::ready) {
          s1 = status_future_1.get();
          if (!s1->ok()) {
            EXPECT_OK(conn2.RollbackTransaction());
          }
        }
        if (!s2 && status_future_2.wait_for(0s) == std::future_status::ready) {
          s2 = status_future_2.get();
          if (!s2->ok()) {
            EXPECT_OK(conn1.RollbackTransaction());
          }
        }
        return s1.has_value() && s2.has_value();
      },
      60s * kTimeMultiplier, "Timed out waiting for status futures to complete"));
  // One of the two connections should have been aborted due to deadlock.
  ASSERT_TRUE(s1->ok() ^ s2->ok());
  // Roll back the surviving transaction; the aborted one was already rolled back above.
  ASSERT_OK(s1->ok() ? conn2.RollbackTransaction() : conn1.RollbackTransaction());
}

class PgObjectLocksTestRF1SessionExpiry : public PgObjectLocksTestRF1 {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_expiration_ms) = kSessionTimeoutMs;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_heartbeat_interval_ms) = kSessionTimeoutMs / 3;
    PgObjectLocksTestRF1::SetUp();

    conn_ = ASSERT_RESULT(Connect());
    LOG(INFO) << "Creating test table";
    ASSERT_OK(conn_->Execute("CREATE TABLE test_table (id INT PRIMARY KEY, value TEXT);"));
  }

  Status WaitToReleaseAllLocks(MonoDelta timeout) {
    LOG(INFO) << "Waiting for locks to be cleaned up";
    return LoggedWaitFor(
        [this]() -> bool {
          auto granted_locks = NumGrantedLocks();
          auto granted_master_locks = NumGrantedLocksOnMaster();
          LOG(INFO) << "Num granted locks: " << granted_locks;
          LOG(INFO) << "Num granted master locks: " << granted_master_locks;
          return granted_locks == 0 && granted_master_locks == 0;
        },
        timeout, "wait for locks to be cleaned up", timeout / 10);
  }

  void ExpireSession(pgwrapper::PGConn& target_conn) {
    auto pid = ASSERT_RESULT(target_conn.FetchRow<int32_t>("SELECT pg_backend_pid();"));
    ExpireSessionWithPid(pid);
  }

  void ExpireSessionWithPid(int32_t pid) {
    LOG(INFO) << "Killing pid " << pid;
    auto res =
        ASSERT_RESULT(conn_->FetchRowAsString(yb::Format("SELECT pg_terminate_backend($0);", pid)));
    LOG(INFO) << "Got " << res;
  }

  uint64_t kSessionTimeoutMs = 6000 * kTimeMultiplier;
  MonoDelta kSessionTimeout = MonoDelta::FromMilliseconds(kSessionTimeoutMs);

 private:
  std::optional<PGConn> conn_;
};

TEST_F(PgObjectLocksTestRF1SessionExpiry, CleanupSharedLocksOnExpiredSessions) {
  auto conn = ASSERT_RESULT(Connect());
  // Clean up a shared lock from the local TServer.
  LOG(INFO) << "Acquiring shared lock on test table in another session";
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'good');"));
  ASSERT_GE(NumGrantedLocks(), 1);
  LOG(INFO) << "Expiring connection";
  ExpireSession(conn);
  ASSERT_OK(WaitToReleaseAllLocks(kSessionTimeout * 2));
}

TEST_F(PgObjectLocksTestRF1SessionExpiry, CleanupExclusiveLocksOnExpiredSessions) {
  auto conn = ASSERT_RESULT(Connect());
  // Clean up an exclusive lock from the master and local TServer.
  LOG(INFO) << "Acquiring exclusive lock on test table";
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
  ASSERT_OK(conn.Execute("LOCK TABLE test_table IN ACCESS EXCLUSIVE MODE;"));
  ASSERT_GE(NumGrantedLocksOnMaster(), 1);
  ASSERT_GE(NumGrantedLocks(), 1);
  LOG(INFO) << "Expiring connection";
  ExpireSession(conn);
  ASSERT_OK(WaitToReleaseAllLocks(kSessionTimeout * 2));
}

TEST_F(PgObjectLocksTestRF1SessionExpiry, CleanupReadOnlyLocksOnExpiredSessions) {
  auto conn = ASSERT_RESULT(Connect());
  // Clean up a shared lock from the local TServer.
  LOG(INFO) << "Acquiring shared lock on test table in another session";
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
  ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) from test_table;"));
  ASSERT_GE(NumGrantedLocks(), 1);
  LOG(INFO) << "Expiring connection";
  ExpireSession(conn);
  ASSERT_OK(WaitToReleaseAllLocks(kSessionTimeout * 2));
}

class PgObjectLocksTestRF1SessionExpiryWithDdl
    : public PgObjectLocksTestRF1SessionExpiry,
      public ::testing::WithParamInterface<bool> {
 protected:
  void SetUp() override {
    allow_ddl_verification_task_ = GetParam();
    PgObjectLocksTestRF1SessionExpiry::SetUp();
  }
  bool allow_ddl_verification_task_;
};

TEST_P(PgObjectLocksTestRF1SessionExpiryWithDdl, CleanupDdlLocksOnExpiredSessions) {
  auto conn = ASSERT_RESULT(Connect());
  auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid();"));
  TestThreadHolder thread_holder;
  // Cause the alter to hang, so that we can kill the session while it is holding the locks.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_alter_table) =
      (allow_ddl_verification_task_ ? "completion" : "alter_schema");
  thread_holder.AddThreadFunctor([&conn]() {
    LOG(INFO) << "Acquiring exclusive lock on test table";
    ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
    auto res = conn.Execute("ALTER TABLE test_table ADD COLUMN bar TEXT");
    LOG(INFO) << "Got " << res;
    // Expect the Alter to fail because we are going to kill the session.
    ASSERT_NOK(res);
  });
  ASSERT_OK(WaitFor(
      [this]() { return NumGrantedLocks() >= 1; }, 5s * kTimeMultiplier,
      "Timed out waiting for num granted locks == 1"));
  LOG(INFO) << "Expiring connection 1";
  SleepFor(1s * kTimeMultiplier);
  ExpireSessionWithPid(pid);
  if (allow_ddl_verification_task_) {
    // Let the Alter proceed, so it creates the verifier task.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_alter_table) = "";
    // Release request will be ignored.
    // ddl verifier will kick in after the txn expires.
    ASSERT_OK(WaitToReleaseAllLocks(60s));
  } else {
    ASSERT_OK(WaitToReleaseAllLocks(kSessionTimeout * 2));
    // Alter may proceed, only after the locks are released.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_alter_table) = "";
  }
}

std::string DdlVerificationTaskToName(
    const ::testing::TestParamInfo<bool>& info) {
  return yb::Format("$0", info.param ? "ReleaseByDdlVerifier" : "ReleaseByLocalTServer");
}

INSTANTIATE_TEST_CASE_P(
    VerifyTxnAtMaster, PgObjectLocksTestRF1SessionExpiryWithDdl,
    ::testing::Values(
      false,
      true
    ),
    DdlVerificationTaskToName);

// Test that the exclusive locks are released only after the DDL schema changes have been applied
// at the docdb layer.
#ifndef NDEBUG
TEST_F(PgObjectLocksTestRF1, ExclusiveLocksRemovedAfterDocDBSchemaChange) {
  CreateTestTable();
  // Force the alter table txn to just return success on commit, and not really wait for
  // docdb to apply the schema changes.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_allow_wait_for_alter_table_to_finish) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_make_global_lock_release_async) = true;

  yb::SyncPoint::GetInstance()->LoadDependency({
    {"ExclusiveLocksRemovedAfterDocDBSchemaChange", "DoReleaseObjectLocksIfNecessary"}});
  yb::SyncPoint::GetInstance()->ClearTrace();
  yb::SyncPoint::GetInstance()->EnableProcessing();

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("ALTER TABLE test ADD COLUMN v1 INT"));

  auto status_future = std::async(std::launch::async, [&conn]() -> Status {
    RETURN_NOT_OK(conn.Fetch("SELECT * FROM test WHERE k=1"));
    return Status::OK();
  });

  EXPECT_OK(WaitFor([&]() {
    return NumWaitingLocks() >= 1;
  }, 5s * kTimeMultiplier, "Timed out waiting for num waiting locks == 1"));
  DEBUG_ONLY_TEST_SYNC_POINT("ExclusiveLocksRemovedAfterDocDBSchemaChange");
  ASSERT_OK(status_future.get());
}
#endif

// An op issued by a PG session before its host TServer lost its YSQL lease, and executed after a
// conflicting lock was granted elsewhere.
YB_DEFINE_ENUM(StaleOpKind, (kWrite)(kRead)(kLockingRead)(kCommit));

class PgObjectLocksTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    LibPqTestBase::UpdateMiniClusterOptions(opts);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vmodule) =
        yb::Format("libpq_utils=1,ts_local_lock_manager=2,$0", FLAGS_vmodule);
    ToggleDDLMode(opts->extra_tserver_flags, /* use_legacy = */ !EnableTableLocks());
    ToggleDDLMode(opts->extra_master_flags, /* use_legacy = */ !EnableTableLocks());
    opts->extra_tserver_flags.emplace_back("--enable_ysql_operation_lease=true");
    opts->extra_tserver_flags.emplace_back("--TEST_tserver_enable_ysql_lease_refresh=true");
    opts->extra_tserver_flags.emplace_back(
        Format("--ysql_lease_refresher_interval_ms=$0", kDefaultYSQLLeaseRefreshIntervalMilli));
    // yb_user_ddls_preempt_auto_analyze works only if enable_object_locking_for_table_locks is off,
    // so disable auto analyze in this test suite.
    opts->extra_tserver_flags.emplace_back("--ysql_enable_auto_analyze=false");
    opts->extra_tserver_flags.emplace_back("--log_ysql_catalog_versions=true");
    opts->extra_tserver_flags.emplace_back("--ysql_log_statement=all");
    opts->extra_tserver_flags.emplace_back(
        Format("--pg_client_session_expiration_ms=$0", kSessionTimeoutMs));
    opts->extra_tserver_flags.emplace_back(
        Format("--pg_client_heartbeat_interval_ms=$0", kSessionTimeoutMs / 3));

    opts->extra_master_flags.emplace_back("--enable_ysql_operation_lease=true");
    opts->extra_master_flags.emplace_back(
        Format("--master_ysql_operation_lease_ttl_ms=$0", MasterYSQLLeaseTTLMilli()));
  }

  int GetNumTabletServers() const override {
    return 3;
  }

  virtual uint64_t MasterYSQLLeaseTTLMilli() const {
    return kDefaultMasterYSQLLeaseTTLMilli;
  }

  virtual bool EnableTableLocks() const {
    return true;
  }

  // See the StaleOpKind tests below.
  void TestStaleOpRejectedUnderConflictingLock(StaleOpKind kind);

  void testConcurrentAlterSelect(bool fresh_catalog_cache) {
    const auto ts1_idx = 0;
    const auto ts2_idx = 1;
    auto* ts1 = cluster_->tablet_server(ts1_idx);
    auto* ts2 = cluster_->tablet_server(ts2_idx);

    auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

    ASSERT_OK(conn1.Execute("CREATE TABLE t1(c1 INT, c2 INT)"));
    ASSERT_OK(conn2.Execute("INSERT INTO t1 VALUES (1, 2)"));

    if (fresh_catalog_cache) {
      // Reset to new conns so we don't retain any catalog cache entries
      conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
      conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    } else {
      auto row1 = ASSERT_RESULT(conn2.FetchRowAsString("SELECT * FROM t1"));
      LOG(INFO) << "Row was " << row1;
    }
    ASSERT_OK(cluster_->SetFlag(
        ts2,
        "TEST_tserver_disable_catalog_refresh_on_heartbeat",
        "true"));

    ASSERT_OK(conn1.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
    ASSERT_OK(conn2.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
    LOG(INFO) << "conn1: Acquiring exclusive lock on test table";
    ASSERT_OK(conn1.Execute("ALTER TABLE t1 DROP COLUMN c2"));

    TestThreadHolder thread_holder;
    thread_holder.AddThreadFunctor([&conn2]() {
      LOG(INFO) << "conn2: going to wait on conn1's table lock";
      // without propagation of inval msgs on lock acquire, this statement would hit a
      // schema mismatch error
      auto row2 = ASSERT_RESULT(conn2.FetchRowAsString("SELECT * FROM t1"));
      LOG(INFO) << "Row was " << row2;
    });

    ASSERT_OK(conn1.Execute("COMMIT"));
    thread_holder.JoinAll();
    ASSERT_OK(conn2.Execute("COMMIT"));

    ASSERT_OK(cluster_->SetFlag(
        ts2,
        "TEST_tserver_disable_catalog_refresh_on_heartbeat",
        "false"));
    LOG(INFO) << "Verifying new conns go through";
    auto conn4 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    ASSERT_OK(conn4.Fetch("SELECT * FROM t1"));
  }

  void testSyncReleaseForGlobalLocksAndDdls() {
    auto* ts1 = cluster_->tablet_server(0);
    auto* ts2 = cluster_->tablet_server(1);

    constexpr auto kRole = "test_role";
    constexpr auto kTable = "test_table";

    auto admin_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    const auto db_name =
        ASSERT_RESULT(admin_conn.FetchRow<std::string>("SELECT current_database()"));

    ASSERT_OK(admin_conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTable));
    ASSERT_OK(admin_conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kTable));
    ASSERT_OK(admin_conn.ExecuteFormat("CREATE ROLE $0 LOGIN", kRole));
    ASSERT_OK(admin_conn.ExecuteFormat(
        "GRANT CONNECT ON DATABASE $0 TO $1",
        PqEscapeIdentifier(db_name),
        PqEscapeIdentifier(kRole)));
    ASSERT_OK(admin_conn.ExecuteFormat("GRANT USAGE ON SCHEMA public TO $0", kRole));
    ASSERT_OK(admin_conn.ExecuteFormat(
        "GRANT ALL PRIVILEGES ON TABLE $0 TO $1", kTable, kRole));

    auto role_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsAsUser(*ts2, kRole));
    ASSERT_OK(role_conn.FetchMatrix(
        Format("SELECT * FROM $0 WHERE k = 1", kTable), 1 /* rows */, 2 /* columns */));

    ASSERT_OK(cluster_->SetFlag(
        ts2,
        "TEST_tserver_disable_catalog_refresh_on_heartbeat",
        "true"));

    // Delay the release of locks, so that the test fails if lock release is made async.
    ASSERT_OK(cluster_->SetFlagOnTServers("TEST_delay_release_locks_ms", "3000"));
    ASSERT_OK(admin_conn.ExecuteFormat("REVOKE ALL PRIVILEGES ON TABLE $0 FROM $1", kTable, kRole));

    ASSERT_NOK_STR_CONTAINS(
        role_conn.FetchMatrix(
            Format("SELECT * FROM $0 WHERE k = 1", kTable), 1 /* rows */, 2 /* columns */),
        "permission denied");

    ASSERT_OK(cluster_->SetFlag(
        ts2,
        "TEST_tserver_disable_catalog_refresh_on_heartbeat",
        "false"));
    ASSERT_OK(cluster_->SetFlagOnTServers("TEST_delay_release_locks_ms", "0"));
  }

 private:
  const uint64_t kSessionTimeoutMs = 10000 * kTimeMultiplier;
};

class PgObjectLocksTestAbortTxns : public PgObjectLocksTest,
                                   public ::testing::WithParamInterface<bool> {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->extra_master_flags.emplace_back("--ysql_colocate_database_by_default=true");
    opts->extra_tserver_flags.emplace_back("--ysql_colocate_database_by_default=true");
  }

  bool EnableTableLocks() const override {
    return GetParam();
  }
};

TEST_P(PgObjectLocksTestAbortTxns, TestDDLAbortsTxns) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
  ASSERT_OK(conn.Execute("CREATE DATABASE testdb with colocation=true"));

  auto conn1 = ASSERT_RESULT(ConnectToDB("testdb"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT) with (colocated=true)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test2(k INT PRIMARY KEY, v INT) with (colocated=true)"));

  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  auto conn2 = ASSERT_RESULT(ConnectToDB("testdb"));
  ASSERT_OK(conn2.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn2.Execute("ALTER TABLE test2 ADD COLUMN v1 INT"));
  ASSERT_OK(conn2.Execute("COMMIT"));

  if (EnableTableLocks()) {
    ASSERT_OK(conn1.Execute("COMMIT"));
  } else {
    ASSERT_NOK(conn1.Execute("COMMIT"));
  }
}

INSTANTIATE_TEST_CASE_P(
    TableLocksEnabled, PgObjectLocksTestAbortTxns, ::testing::Bool(),
    ::testing::PrintToStringParamName());

// The cluster starts in the mode GetParam() asks for and TServer 1 is restarted into the opposite
// mode below, so the two connections used by the test run against nodes in different modes.
class PgObjectLocksTestAbortTxnsInMixedMode : public PgObjectLocksTestAbortTxns {};

// We create connections to 2 different nodes.
// And try combinations where the nodes may or may not be using table locks.
TEST_P(PgObjectLocksTestAbortTxnsInMixedMode, TestDDLAbortsTxnsInMixedMode) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb with colocation=true"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test1(k INT PRIMARY KEY, v INT) with (colocated=true)"));
    ASSERT_OK(conn.Execute("CREATE TABLE test2(k INT PRIMARY KEY, v INT) with (colocated=true)"));
  }

  const bool ddl_using_table_locks = GetParam();
  const bool ts1_should_use_table_locks = !ddl_using_table_locks;

  auto* ts1 = cluster_->tablet_server(0);
  // Restart TServer 1. To start with table locks in the opposite mode of ddl_using_table_locks.
  ts1->Shutdown();
  LogWaiter log_waiter(ts1, "Received new lease epoch");
  // Append the flags here rather than pass them as an argument to Restart to ensure that these
  // take precedence over the value set by GetParam()
  ToggleDDLMode(*ts1->mutable_flags(), /* use_legacy = */ !ts1_should_use_table_locks);
  ASSERT_OK(ts1->Restart(ExternalMiniClusterOptions::kDefaultStartCqlProxy));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn1.Execute("INSERT INTO test1 SELECT generate_series(1,11), 0"));

  auto* ts2 = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts2, "testdb"));
  ASSERT_OK(conn2.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn2.Execute("ALTER TABLE test2 ADD COLUMN v1 INT"));
  ASSERT_OK(conn2.Execute("COMMIT"));

  // The DML txn should be aborted because at least one of the DDL/DML is not
  // using table locks.
  ASSERT_NOK(conn1.Execute("COMMIT"));
}

INSTANTIATE_TEST_CASE_P(
    TableLocksEnabled, PgObjectLocksTestAbortTxnsInMixedMode, ::testing::Bool(),
    ::testing::PrintToStringParamName());

class PgObjectLocksTestMixModeDuringPromotion : public PgObjectLocksTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    // Start off with the flag disabled.
    opts->extra_tserver_flags.emplace_back("--ysql_yb_enable_global_object_locking_infra=false");
    // These tests run DDLs with global object locks concurrently.
    opts->extra_tserver_flags.emplace_back("--ysql_enable_concurrent_ddl=true");
  }

  // Promotes the infra auto flag on ts2 and returns a connection there whose open new mode
  // transaction holds an ACCESS EXCLUSIVE lock on `table`. A transaction on ts1 that takes SHARE on
  // `table` waits on it in new mode. In legacy mode it sends only locks of ROW EXCLUSIVE or weaker
  // (PgSession::AcquireObjectLock), so it keeps SHARE in PG and goes on. A read cannot tell the
  // modes apart: both send its ACCESS SHARE lock.
  Result<PGConn> HoldLockInNewMode(const std::string& db, const std::string& table) {
    auto* ts2 = cluster_->tablet_server(1);
    RETURN_NOT_OK(cluster_->SetFlag(ts2, "ysql_yb_enable_global_object_locking_infra", "true"));
    auto holder = VERIFY_RESULT(LibPqTestBase::ConnectToTsForDB(*ts2, db));
    RETURN_NOT_OK(holder.Execute("BEGIN"));
    RETURN_NOT_OK(holder.ExecuteFormat("LOCK TABLE $0 IN ACCESS EXCLUSIVE MODE", table));
    return holder;
  }

  // Promotes the infra auto flag on ts1. The flag reaches a backend as a SIGHUP that it applies in
  // its message loop, so wait until `observer`, a connection to ts1, shows it on.
  Status PromoteInfraFlagAndWait(PGConn& observer) {
    RETURN_NOT_OK(cluster_->SetFlag(
        cluster_->tablet_server(0), "ysql_yb_enable_global_object_locking_infra", "true"));
    return LoggedWaitFor(
        [&observer]() -> Result<bool> {
          return VERIFY_RESULT(observer.FetchRow<std::string>(
                     "SHOW yb_enable_global_object_locking_infra")) == "on";
        },
        MonoDelta::FromSeconds(kTimeMultiplier * 60), "promotion to reach the backends");
  }

  // Runs `query` on ts1 so that the infra auto flag is promoted between its Parse and its Execute,
  // and returns the error message, empty on success.
  //
  // Probe for global object locks, unless `locked_table` is empty: a transaction with global object
  // locks on ts2 holds an ACCESS EXCLUSIVE lock on `locked_table` (HoldLockInNewMode). A
  // transaction of the statement that takes SHARE or stronger on it waits on that lock until
  // statement_timeout with global object locks, and goes on without them.
  //
  // Pipeline mode keeps Parse and Execute in separate protocol messages of one open transaction:
  // Parse starts the transaction and latches the flag, and the backend applies the promotion in
  // its message loop before it runs Execute.
  Result<std::string> ExecuteAcrossPromotion(
      const std::string& db, const std::string& query, const std::string& locked_table) {
    auto* ts1 = cluster_->tablet_server(0);
    std::optional<PGConn> holder;
    if (!locked_table.empty()) {
      holder = VERIFY_RESULT(HoldLockInNewMode(db, locked_table));
    }

    // Used to observe that the promotion has reached ts1's backends.
    auto observer = VERIFY_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, db));

    // With the probe, statement_timeout ends its lock wait. Without it, it only guards against a
    // hang: CREATE INDEX makes each tserver build relcaches from scratch in several phases.
    const auto statement_timeout_ms = (holder ? 5000 : 60000) * kTimeMultiplier;
    const auto conn_str = Format(
        "host=$0 port=$1 dbname=$2 user=$3 options='-c statement_timeout=$4'", ts1->bind_host(),
        ts1->ysql_port(), db, PGConnSettings::kDefaultUser, statement_timeout_ms);
    PGConnPtr conn(PQconnectdb(conn_str.c_str()));
    SCHECK_EQ(PQstatus(conn.get()), CONNECTION_OK, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(PQenterPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(
        PQsendPrepare(conn.get(), "stmt", query.c_str(), 0, nullptr), 1, IllegalState,
        PQerrorMessage(conn.get()));
    SCHECK_EQ(PQsendFlushRequest(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(PQflush(conn.get()), 0, IllegalState, PQerrorMessage(conn.get()));
    {
      PGResultPtr res(PQgetResult(conn.get()));
      SCHECK_EQ(
          PQresultStatus(res.get()), PGRES_COMMAND_OK, IllegalState,
          PQresultErrorMessage(res.get()));
    }

    RETURN_NOT_OK(PromoteInfraFlagAndWait(observer));

    SCHECK_EQ(
        PQsendQueryPrepared(conn.get(), "stmt", 0, nullptr, nullptr, nullptr, 0), 1, IllegalState,
        PQerrorMessage(conn.get()));
    SCHECK_EQ(PQpipelineSync(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(PQflush(conn.get()), 0, IllegalState, PQerrorMessage(conn.get()));

    // A NULL result only delimits one pipelined command's results from the next, so read on until
    // the sync point that ends the pipeline.
    std::string error_message;
    for (bool done = false; !done;) {
      PGResultPtr res(PQgetResult(conn.get()));
      if (!res) {
        SCHECK_NE(PQstatus(conn.get()), CONNECTION_BAD, IllegalState, PQerrorMessage(conn.get()));
        continue;
      }
      const auto status = PQresultStatus(res.get());
      if (status == PGRES_PIPELINE_SYNC) {
        done = true;
      } else if (status == PGRES_FATAL_ERROR) {
        error_message = PQresultErrorMessage(res.get());
      }
    }
    LOG(INFO) << query << " returned: " << error_message;

    if (holder) {
      RETURN_NOT_OK(holder->Execute("ROLLBACK"));
    }
    return error_message;
  }
};

TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestMixModeDuringPromotion) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  }

  // Promote ts1 to use table locks before the DDL.
  auto* ts1 = cluster_->tablet_server(0);
  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));

  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_OK(cluster_->SetFlag(ts2, "ysql_yb_enable_global_object_locking_infra", "true"));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts2, "testdb"));
  const auto kStatementTimeoutSec = 2;
  ASSERT_OK(conn2.ExecuteFormat("SET statement_timeout = '$0s';", kStatementTimeoutSec));

  // The DML should fail because it cannot get the table lock.
  ASSERT_NOK(conn2.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  ASSERT_OK(conn1.Execute("COMMIT"));

  // The DML should now succeed.
  ASSERT_OK(conn2.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));
}

TEST_F(
    PgObjectLocksTestMixModeDuringPromotion, TestLocksTakenAfterPromotionWithExistingConnections) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  }

  // Promote ts1 to use table locks before the DDL.
  auto* ts1 = cluster_->tablet_server(0);
  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  auto* ts2 = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts2, "testdb"));

  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));
  ASSERT_OK(cluster_->SetFlag(ts2, "ysql_yb_enable_global_object_locking_infra", "true"));

  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));

  const auto kStatementTimeoutSec = 2;
  ASSERT_OK(conn2.ExecuteFormat("SET statement_timeout = '$0s';", kStatementTimeoutSec));

  // The DML should fail because it cannot get the table lock.
  ASSERT_NOK(conn2.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));
}

TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestConcurrentTxnsMayNotTakeTableLocks) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  }

  // Promote ts1 to use table locks before the DDL.
  auto* ts1 = cluster_->tablet_server(0);
  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  auto* ts2 = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts2, "testdb"));

  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION"));

  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));
  ASSERT_OK(cluster_->SetFlag(ts2, "ysql_yb_enable_global_object_locking_infra", "true"));

  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));

  const auto kStatementTimeoutSec = 2;
  ASSERT_OK(conn2.ExecuteFormat("SET statement_timeout = '$0s';", kStatementTimeoutSec));

  // The DML should NOT fail because it can get the table lock.
  ASSERT_OK(conn2.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));
}

// A transaction must not change its mode of catalog operations partway through: catalog reads
// would move between the legacy mode (the catalog session, with its own catalog read time) and the
// PG mode (the transactional session, with a catalog snapshot read time), changing catalog
// visibility under an open transaction. A transaction that takes object locks uses the PG mode of
// catalog operations from its first statement, whether or not it latched the object locking infra
// auto flag, so promoting the flag under it changes nothing.
//
// The read path is observed through the read point that PgSession::UpdateReadPointForCatalogOps()
// logs under yb_debug_log_snapshot_mgmt, which runs only on the non-legacy path.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestCatalogOpModeStableAcrossPromotion) {
  const std::string kCatalogSnapshotLogLine = "Using catalog snapshot read time serial number";
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  }

  auto* ts1 = cluster_->tablet_server(0);
  auto admin = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  ASSERT_OK(conn.Execute("SET yb_debug_log_snapshot_mgmt = true"));

  // Each read below is of a relation this backend has never seen, so the lookup cannot be served
  // from its caches and has to issue a catalog read.
  ASSERT_OK(admin.Execute("CREATE TABLE cold0(k INT PRIMARY KEY, v INT)"));
  {
    // This transaction latches the pre-promotion value of the auto flag.
    ASSERT_OK(conn.Execute("BEGIN TRANSACTION"));
    {
      LogWaiter log_waiter(ts1, kCatalogSnapshotLogLine);
      ASSERT_OK(conn.FetchAllAsString("SELECT * FROM cold0"));
      ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
    }

    ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));

    ASSERT_OK(admin.Execute("CREATE TABLE cold(k INT PRIMARY KEY, v INT)"));
    {
      LogWaiter log_waiter(ts1, kCatalogSnapshotLogLine);
      ASSERT_OK(conn.FetchAllAsString("SELECT * FROM cold"));
      ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
    }
    ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 1)"));
    ASSERT_OK(conn.Execute("COMMIT"));
  }

  // The next transaction latches the promoted value and uses the same mode of catalog operations.
  // It needs a catalog read of its own, so read another relation this backend has not seen before.
  {
    ASSERT_OK(admin.Execute("CREATE TABLE cold2(k INT PRIMARY KEY, v INT)"));
    LogWaiter log_waiter(ts1, kCatalogSnapshotLogLine);
    ASSERT_OK(conn.Execute("BEGIN TRANSACTION"));
    ASSERT_OK(conn.FetchAllAsString("SELECT * FROM cold2"));
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
  }
}

// Transactional DDL is part of the object locking feature, so it follows the object locking infra
// auto flag that the transaction latched when it began. A transaction that started before the
// promotion must keep running DDLs in an autonomous transaction, so its CREATE TABLE survives a
// rollback; the next transaction runs the DDL inside the transaction block, so its CREATE TABLE is
// rolled back with it.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestDdlTxnBlockModeStableAcrossPromotion) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
  }

  auto* ts1 = cluster_->tablet_server(0);
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));

  // This transaction latches the pre-promotion value of the auto flag.
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn.Execute("CREATE TABLE pre_promotion(k INT PRIMARY KEY)"));

  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));

  ASSERT_OK(conn.Execute("ROLLBACK"));
  // The DDL ran in an autonomous transaction, so the table is still there.
  ASSERT_OK(conn.FetchAllAsString("SELECT * FROM pre_promotion"));

  // The next transaction latches the promoted value and runs the DDL inside the transaction block.
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION"));
  ASSERT_OK(conn.Execute("CREATE TABLE post_promotion(k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_NOK(conn.FetchAllAsString("SELECT * FROM post_promotion"));
}

// A statement never changes object locking mode while it runs, even when the infra auto
// flag is promoted between its Parse and its Execute. Multi-table ANALYZE commits before each
// table, through YbCommitTransactionCommandIntermediate() (vacuum.c). So it analyzes `probe` in a
// later transaction than the one Parse started. That transaction must stay in legacy mode and not
// wait on the lock ts2 holds.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeStableDuringStatement) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
  }
  ASSERT_EQ(ASSERT_RESULT(ExecuteAcrossPromotion("testdb", "ANALYZE test, probe", "probe")), "");
}

// Same as TestModeStableDuringStatement, for a transaction a procedure starts with COMMIT. It
// starts through StartTransactionCommand() directly, as the CREATE INDEX phases do, not through the
// intermediate commit.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeStableAcrossProcedureCommit) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute(R"#(
        CREATE PROCEDURE commit_then_read() LANGUAGE plpgsql AS $$
        BEGIN
          INSERT INTO test VALUES (1, 1);
          COMMIT;
          LOCK TABLE probe IN SHARE MODE;
        END $$)#"));
  }
  ASSERT_EQ(
      ASSERT_RESULT(ExecuteAcrossPromotion("testdb", "CALL commit_then_read()", "probe")), "");
}

// Same as TestModeStableAcrossProcedureCommit, for a COMMIT two procedure calls deep: CALL
// outer_proc() calls inner_proc(), which creates an index and COMMITs. A CREATE INDEX below the top
// level always builds in one transaction (IsInTransactionBlock() is true when !isTopLevel), so
// the nested statement that starts a new transaction is the COMMIT.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeStableAcrossNestedProcedureCommit) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute(R"#(
        CREATE PROCEDURE inner_proc() LANGUAGE plpgsql AS $$
        BEGIN
          CREATE INDEX test_v ON test(v);
          COMMIT;
          LOCK TABLE probe IN SHARE MODE;
        END $$)#"));
    ASSERT_OK(conn.Execute(R"#(
        CREATE PROCEDURE outer_proc() LANGUAGE plpgsql AS $$
        BEGIN
          CALL inner_proc();
        END $$)#"));
  }
  ASSERT_EQ(ASSERT_RESULT(ExecuteAcrossPromotion("testdb", "CALL outer_proc()", "probe")), "");
}

// Same as TestModeStableAcrossProcedureCommit, for COMMIT in a DO block.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeStableAcrossDoBlockCommit) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
  }
  ASSERT_EQ(ASSERT_RESULT(ExecuteAcrossPromotion("testdb", R"#(
      DO $$
      BEGIN
        INSERT INTO test VALUES (1, 1);
        COMMIT;
        LOCK TABLE probe IN SHARE MODE;
      END $$)#", "probe")), "");
}

// The CREATE INDEX phases start their transactions through StartTransactionCommand() directly.
// Without the pin, the phases after the first run in new mode on state the first built in legacy
// mode, and the statement fails ("Expected non-null kPgSession txn"). It runs without the lock
// probe: CREATE INDEX waits for every backend to reach its new catalog version, which a lock holder
// idle in an older transaction never does.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeStableAcrossCreateIndexPhases) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
  }
  ASSERT_EQ(
      ASSERT_RESULT(ExecuteAcrossPromotion("testdb", "CREATE INDEX probe_v ON probe(v)", "")),
      "");
}

// A statement that fails must not leave the backend counted as inside a statement: the next
// statement would then never read the infra auto flag and would stay in legacy mode after the
// promotion.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestModeLatchedAfterStatementError) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
  }
  auto* ts1 = cluster_->tablet_server(0);
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  ASSERT_NOK(conn.Fetch("SELECT * FROM no_such_table"));

  auto holder = ASSERT_RESULT(HoldLockInNewMode("testdb", "probe"));
  ASSERT_OK(PromoteInfraFlagAndWait(conn));

  // In new mode a SHARE lock waits on the lock ts2 holds until statement_timeout, and so does an
  // ANALYZE that starts after the promotion.
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = '$0s'", 5 * kTimeMultiplier));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_NOK(conn.Execute("LOCK TABLE probe IN SHARE MODE"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_NOK(conn.Execute("ANALYZE probe"));
  ASSERT_OK(holder.Execute("ROLLBACK"));
}

// COMMIT AND CHAIN starts its next transaction inside the COMMIT statement, so that transaction
// keeps the mode of the one it follows, even after a promotion. The next statement that starts its
// own transaction takes the new value.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, TestChainedTxnKeepsMode) {
  {
    auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
    ASSERT_OK(conn.Execute("CREATE DATABASE testdb;"));
    conn = ASSERT_RESULT(ConnectToDB("testdb"));
    ASSERT_OK(conn.Execute("CREATE TABLE probe(k INT PRIMARY KEY, v INT)"));
  }
  auto* ts1 = cluster_->tablet_server(0);
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "testdb"));
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = '$0s'", 5 * kTimeMultiplier));
  ASSERT_OK(conn.Execute("BEGIN"));

  auto holder = ASSERT_RESULT(HoldLockInNewMode("testdb", "probe"));
  ASSERT_OK(PromoteInfraFlagAndWait(conn));

  // The open transaction and its chained successor stay in legacy mode, so their SHARE locks do not
  // wait.
  ASSERT_OK(conn.Execute("LOCK TABLE probe IN SHARE MODE"));
  ASSERT_OK(conn.Execute("COMMIT AND CHAIN"));
  ASSERT_OK(conn.Execute("LOCK TABLE probe IN SHARE MODE"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_NOK(conn.Execute("LOCK TABLE probe IN SHARE MODE"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(holder.Execute("ROLLBACK"));
}

// Test for #32224.
//
// A transaction without global object locks keeps the tablets' catalog version check. Usually its
// next new lock refreshes its catalog cache first, so this
// reads from a cursor opened before a breaking DDL: the FETCH takes no new lock and is not planned
// again, so it reaches the tablet with the old catalog version, and the tablet must reject it.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, LegacyCursorStoppedByCatalogVersionCheck) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE ROLE r"));
    // One range-sharded tablet and no sort, so the cursor reads the table page by page.
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT, v INT, PRIMARY KEY (k ASC))"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 100), 0"));
    ASSERT_OK(conn.Execute("GRANT SELECT ON test TO r"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  // One row per page, so that reading the rest of the cursor below needs more requests.
  ASSERT_OK(legacy_conn.Execute("SET yb_fetch_row_limit = 1"));
  ASSERT_OK(legacy_conn.Execute("SET ROLE r"));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(legacy_conn.Execute("DECLARE c CURSOR FOR SELECT k FROM test"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int32_t>("FETCH 1 FROM c")), 1);

  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->SetFlag(
        cluster_->tablet_server(i), "ysql_yb_enable_global_object_locking_infra", "true"));
  }
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute("REVOKE SELECT ON test FROM r"));
  WaitForCatalogVersionToPropagate();

  auto result = legacy_conn.FetchAllAsString("FETCH ALL FROM c");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().ToString(),
      "The catalog snapshot used for this transaction has been invalidated");
  ASSERT_OK(legacy_conn.Execute("ROLLBACK"));
}

// The counterpart of LegacyCursorStoppedByCatalogVersionCheck for a transaction with global object
// locks. The tablets skip the catalog version check for it, and PG checks table privileges only
// when the cursor is opened, so a cursor opened before a REVOKE reads to the end, as in PG. The
// next statement of the transaction is planned again and fails PG's privilege check.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, CursorWithGlobalLocksReadsToEndAfterRevoke) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE ROLE r"));
    // One range-sharded tablet and no sort, so the cursor reads the table page by page.
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT, v INT, PRIMARY KEY (k ASC))"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 100), 0"));
    ASSERT_OK(conn.Execute("GRANT SELECT ON test TO r"));
  }
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->SetFlag(
        cluster_->tablet_server(i), "ysql_yb_enable_global_object_locking_infra", "true"));
  }

  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  // One row per page, so that reading the rest of the cursor below needs more requests.
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 1"));
  ASSERT_OK(conn.Execute("SET ROLE r"));
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(conn.Execute("DECLARE c CURSOR FOR SELECT k FROM test"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("FETCH 1 FROM c")), 1);

  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute("REVOKE SELECT ON test FROM r"));
  WaitForCatalogVersionToPropagate();

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH ALL FROM c")).size(), 99);
  ASSERT_NOK_STR_CONTAINS(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test"), "permission denied");
  ASSERT_OK(conn.Execute("ROLLBACK"));
}

// Tests for #36572.
//
// A DDL with global object locks relies on object locks to wait for, or block, concurrent DMLs. A
// transaction that started without global object locks, before the object locking infra auto flag
// was promoted, must still take local DML object locks so that the DDL sees it, and its first lock
// on a table after the DDL must refresh its catalog cache. Otherwise its stale writes skip a new
// index entry or a new foreign key check.
//
// The parameter says whether the legacy transaction's node is promoted before the DDL. The DDL
// always runs on a promoted node.
class PgObjectLocksTestLegacyTxnVsNewDdl : public PgObjectLocksTestMixModeDuringPromotion,
                                           public ::testing::WithParamInterface<bool> {
 protected:
  // READ COMMITTED is off by default in debug builds, where it runs as REPEATABLE READ.
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTestMixModeDuringPromotion::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--yb_enable_read_committed_isolation=true");
    // WaitForWaitForLockers reads the wait from ASH.
    opts->extra_tserver_flags.emplace_back("--ysql_yb_enable_ash=true");
  }

  void PromoteForDdl() {
    ASSERT_OK(cluster_->SetFlag(
        cluster_->tablet_server(1), "ysql_yb_enable_global_object_locking_infra", "true"));
    if (GetParam()) {
      ASSERT_OK(cluster_->SetFlag(
          cluster_->tablet_server(0), "ysql_yb_enable_global_object_locking_infra", "true"));
    }
  }

  // Waits until pg_locks shows a waiting `mode` lock on `table`.
  void WaitForWaitingLock(const std::string& table, const std::string& mode) {
    auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(0)));
    ASSERT_OK(observer.Execute("SET yb_locks_min_txn_age = '0s'"));
    ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
      // pg_locks asks every transaction status tablet, and a tablet whose leader just moved fails
      // the query for a moment (the load balancer still moves leaders right after the cluster
      // starts), so keep polling on an error.
      auto waiting = observer.FetchRow<int64_t>(Format(
          "SELECT COUNT(*) FROM pg_locks WHERE relation = '$0'::regclass"
          " AND mode = '$1' AND NOT granted", table, mode));
      if (!waiting.ok()) {
        LOG(INFO) << "pg_locks: " << waiting.status();
        return false;
      }
      return *waiting > 0;
    }, 15s * kTimeMultiplier, Format("a $0 on $1 to wait", mode, table)));
  }

  // Waits until ASH on ts2 samples a backend there waiting in WaitForLockers, which a CREATE INDEX
  // with global object locks calls before the backfill. That wait does not show in pg_locks.
  void WaitForWaitForLockers() {
    auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(1)));
    ASSERT_OK(LoggedWaitFor([&observer]() -> Result<bool> {
      auto waiting = observer.FetchRow<int64_t>(
          "SELECT COUNT(*) FROM yb_active_session_history"
          " WHERE wait_event_aux = 'WaitForLockersMultiple'");
      if (!waiting.ok()) {
        LOG(INFO) << "yb_active_session_history: " << waiting.status();
        return false;
      }
      return *waiting > 0;
    }, 30s * kTimeMultiplier, "the CREATE INDEX to wait in WaitForLockers"));
  }

  void CheckIndex(PGConn& conn, int64_t expected_rows_with_v_42) {
    ASSERT_OK(conn.Fetch("SELECT yb_index_check('test_v_idx'::regclass)"));
    ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM test WHERE v = 42")), expected_rows_with_v_42);
    ASSERT_OK(conn.Execute("SET enable_seqscan = on"));
    ASSERT_OK(conn.Execute("SET enable_indexscan = off"));
    ASSERT_OK(conn.Execute("SET enable_bitmapscan = off"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM test WHERE v = 42")), expected_rows_with_v_42);
  }

  static constexpr auto kAddForeignKey =
      "ALTER TABLE child ADD CONSTRAINT child_fk FOREIGN KEY (parent_k) REFERENCES parent(k)";

  void CreateParentAndChild() {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(0)));
    ASSERT_OK(conn.Execute("CREATE TABLE parent(k INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute("CREATE TABLE child(k INT PRIMARY KEY, parent_k INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO parent SELECT generate_series(1, 10)"));
    ASSERT_OK(conn.Execute("INSERT INTO child VALUES (1, 1)"));
  }

  // Child rows without a parent are allowed only while child_fk does not exist.
  void CheckNoOrphans(PGConn& conn) {
    if (ASSERT_RESULT(conn.FetchRow<int64_t>(
            "SELECT COUNT(*) FROM pg_constraint WHERE conname = 'child_fk'")) == 0) {
      return;
    }
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM child c WHERE NOT EXISTS "
        "(SELECT 1 FROM parent p WHERE p.k = c.parent_k)")), 0);
  }
};

// The transactions without global object locks only read the table before the CREATE INDEX, so the
// CREATE INDEX does not wait for them. Their INSERTs after the build must succeed and add the index
// entries. Before the fix, the INSERTs failed with a schema version mismatch. One transaction per
// isolation level: in READ COMMITTED each statement takes a new snapshot, but the catalog cache
// still lives for the whole transaction.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyWriteMaintainsNewIndex) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  const std::vector<std::string> isolation_levels = {"repeatable read", "read committed"};
  std::vector<PGConn> legacy_conns;
  for (const auto& isolation_level : isolation_levels) {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.ExecuteFormat("BEGIN TRANSACTION ISOLATION LEVEL $0", isolation_level));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(
        "SHOW yb_effective_transaction_isolation_level")), isolation_level);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
    legacy_conns.push_back(std::move(conn));
  }

  ASSERT_NO_FATALS(PromoteForDdl());
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute("CREATE INDEX test_v_idx ON test(v)"));

  for (size_t i = 0; i < legacy_conns.size(); ++i) {
    ASSERT_OK(legacy_conns[i].ExecuteFormat("INSERT INTO test VALUES ($0, 42)", 100 + i));
    ASSERT_OK(legacy_conns[i].Execute("COMMIT"));
  }

  ASSERT_NO_FATALS(CheckIndex(ddl_conn, legacy_conns.size()));
}

// The legacy transaction writes the table before the CREATE INDEX, so the CREATE INDEX must wait
// for it to finish before the backfill. Before the fix, the backfill read the row before the
// UPDATE committed, and the committed UPDATE left the index entry with the old value. One
// transaction per isolation level: the CREATE INDEX must wait for both.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, CreateIndexWaitsForLegacyWriter) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  const std::vector<std::string> isolation_levels = {"repeatable read", "read committed"};
  std::vector<PGConn> legacy_conns;
  for (size_t i = 0; i < isolation_levels.size(); ++i) {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.ExecuteFormat("BEGIN TRANSACTION ISOLATION LEVEL $0", isolation_levels[i]));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(
        "SHOW yb_effective_transaction_isolation_level")), isolation_levels[i]);
    ASSERT_OK(conn.ExecuteFormat("UPDATE test SET v = 42 WHERE k = $0", i + 1));
    legacy_conns.push_back(std::move(conn));
  }

  ASSERT_NO_FATALS(PromoteForDdl());
  auto create_index_future = std::async(std::launch::async, [&]() -> Status {
    auto ddl_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return ddl_conn.Execute("CREATE INDEX test_v_idx ON test(v)");
  });
  ASSERT_NO_FATALS(WaitForWaitForLockers());

  for (auto& legacy_conn : legacy_conns) {
    ASSERT_EQ(create_index_future.wait_for(0s), std::future_status::timeout);
    ASSERT_OK(legacy_conn.Execute("COMMIT"));
  }
  ASSERT_OK(create_index_future.get());

  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_NO_FATALS(CheckIndex(conn, legacy_conns.size()));
}

// The legacy transaction deletes a referenced parent row before the ADD FOREIGN KEY, so the ADD
// FOREIGN KEY must wait for it before validating the existing child rows, and then fail.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, AddForeignKeyWaitsForLegacyDelete) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_NO_FATALS(CreateParentAndChild());

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(legacy_conn.Execute("DELETE FROM parent WHERE k = 1"));

  ASSERT_NO_FATALS(PromoteForDdl());
  auto add_fk_future = std::async(std::launch::async, [&]() -> Status {
    auto ddl_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return ddl_conn.Execute(kAddForeignKey);
  });
  ASSERT_NO_FATALS(WaitForWaitingLock("parent", "ShareRowExclusiveLock"));
  ASSERT_EQ(add_fk_future.wait_for(0s), std::future_status::timeout);

  ASSERT_OK(legacy_conn.Execute("COMMIT"));
  auto add_fk_status = add_fk_future.get();
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_NO_FATALS(CheckNoOrphans(conn));
  ASSERT_NOK(add_fk_status);
  ASSERT_STR_CONTAINS(add_fk_status.ToString(), "violates foreign key constraint");
}

// The legacy transaction only reads the parent table before the ADD FOREIGN KEY, so the ADD
// FOREIGN KEY does not wait for it. Its DELETE of a referenced parent row after that must fail.
// Before the fix, its catalog cache had no foreign key trigger, so the DELETE left an orphan.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyDeleteChecksNewForeignKey) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_NO_FATALS(CreateParentAndChild());

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM parent")), 10);

  ASSERT_NO_FATALS(PromoteForDdl());
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute(kAddForeignKey));

  auto delete_status = legacy_conn.Execute("DELETE FROM parent WHERE k = 1");
  ASSERT_NOK(delete_status);
  ASSERT_STR_CONTAINS(delete_status.ToString(), "violates foreign key constraint");
  ASSERT_OK(legacy_conn.Execute("ROLLBACK"));

  ASSERT_NO_FATALS(CheckNoOrphans(ddl_conn));
}

// A read-only transaction without global object locks holds local locks too, so its commit must
// release them, or a later DDL with global object locks that needs a conflicting lock waits for the
// next transaction of that session.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyReadOnlyTxnReleasesLocksAtCommit) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(legacy_conn.Execute("COMMIT"));

  ASSERT_NO_FATALS(PromoteForDdl());
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute("SET statement_timeout = '10s'"));
  ASSERT_OK(ddl_conn.Execute("ALTER TABLE test ADD COLUMN v2 INT"));
}

// ROLLBACK TO SAVEPOINT in a read-only transaction without global object locks must release the
// locks taken after the savepoint, as it does with them, or a DDL with global object locks waits
// for the rest of the transaction.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyReadOnlyTxnReleasesLocksAtRollbackToSavepoint) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(legacy_conn.Execute("SAVEPOINT a"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(legacy_conn.Execute("ROLLBACK TO SAVEPOINT a"));

  ASSERT_NO_FATALS(PromoteForDdl());
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.Execute("SET statement_timeout = '10s'"));
  ASSERT_OK(ddl_conn.Execute("ALTER TABLE test ADD COLUMN v2 INT"));
  ASSERT_OK(legacy_conn.Execute("ROLLBACK"));
}

namespace {

// A fast path write from a transaction without global object locks holds a local object lock while
// it waits on a row lock. The transaction on `ddl_conn`, which takes global object locks, holds
// that row lock and then runs an ALTER TABLE, which waits on the object lock. The deadlock detector
// sees the cycle only if the fast path write waits as its object lock owner, as in
// TestDeadlockFastPath; otherwise both sides wait until the ALTER's statement timeout. Exactly one
// of the two writers commits. `while_writer_waits` runs once the fast path write is queued on the
// row lock. Expects table test(k, v) with v = 0 for k = 1.
void CheckFastPathWriteDeadlockIsDetected(
    ExternalMiniCluster& cluster, PGConn ddl_conn, PGConn writer_conn,
    const std::function<void()>& while_writer_waits = {}) {
  ASSERT_OK(ddl_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(ddl_conn.Execute("UPDATE test SET v = v + 1 WHERE k = 1"));

  std::vector<ExternalDaemon*> tservers;
  for (size_t i = 0; i < cluster.num_tablet_servers(); ++i) {
    tservers.push_back(cluster.tablet_server(i));
  }
  ASSERT_OK(cluster.SetFlagOnTServers("vmodule", "wait_queue=4"));
  LogWaiter waiter_log(tservers, "WaitOn: waiter_txn_id=");
  auto writer_future = std::async(std::launch::async, [&writer_conn]() -> Status {
    RETURN_NOT_OK(writer_conn.ExecuteFormat(
        "SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return writer_conn.Execute("UPDATE test SET v = v + 1 WHERE k = 1");
  });
  ASSERT_OK(waiter_log.WaitFor(30s * kTimeMultiplier));
  if (while_writer_waits) {
    ASSERT_NO_FATALS(while_writer_waits());
  }

  ASSERT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 30 * kTimeMultiplier));
  auto alter_status = ddl_conn.Execute("ALTER TABLE test ADD COLUMN v1 INT");
  // A missed cycle leaves the ALTER waiting until its statement timeout.
  ASSERT_STR_NOT_CONTAINS(alter_status.ToString(), "statement timeout");
  // The detector aborts one side. The ALTER's transaction's abort can surface at the ALTER or only
  // at COMMIT; a failed transaction's COMMIT rolls back.
  auto commit_status = ddl_conn.Execute("COMMIT");
  auto writer_status = writer_future.get();
  LOG(INFO) << "ALTER: " << alter_status << ", COMMIT: " << commit_status
            << ", fast path UPDATE: " << writer_status;
  const auto ddl_txn_committed = alter_status.ok() && commit_status.ok();
  ASSERT_NE(ddl_txn_committed, writer_status.ok());
  ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<int32_t>("SELECT v FROM test WHERE k = 1")), 1);
  ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'test' AND "
      "column_name = 'v1'")), ddl_txn_committed ? 1 : 0);
}

}  // namespace

// The fast path writer's transaction latched ysql_yb_enable_global_object_locking_infra off. With
// the parameter true, its node promotes the flag while the write waits.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyFastPathWriteDeadlockIsDetected) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  ASSERT_OK(cluster_->SetFlag(ts2, "ysql_yb_enable_global_object_locking_infra", "true"));
  ASSERT_NO_FATALS(CheckFastPathWriteDeadlockIsDetected(
      *cluster_, ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2)),
      ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1)), [this, ts1] {
        if (GetParam()) {
          ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_enable_global_object_locking_infra", "true"));
        }
      }));
}

// A legacy transaction's lock taken in DDL mode is kept only in PG's local lock table. A DML that
// later takes the same lock in the same transaction finds it there and does not send it, so a new
// mode DDL does not wait for the DML. This gap is accepted. It can hit a lock weaker than a
// writer's RowExclusive that a DDL of the transaction took first: AccessShare (CREATE VIEW, as
// here), or RowShare on the referenced table (the row checks of ADD FOREIGN KEY). The reader keeps
// reading its snapshot and commits.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, NewDdlDoesNotWaitForLockFirstTakenInDdlMode) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  // AccessShare on test, taken in DDL mode.
  ASSERT_OK(legacy_conn.Execute("CREATE VIEW test_view AS SELECT * FROM test"));
  // The same AccessShare on test, taken by a DML.
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);

  ASSERT_NO_FATALS(PromoteForDdl());
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  // If the reader's lock were sent, the ALTER would wait for it and hit this timeout.
  ASSERT_OK(ddl_conn.Execute("SET statement_timeout = '5s'"));
  ASSERT_OK(ddl_conn.Execute("ALTER TABLE test ADD COLUMN v1 INT"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(legacy_conn.Execute("COMMIT"));
}

// A legacy CREATE INDEX takes transaction and session locks that a legacy transaction does not
// send. PG must still record them, since LockRelationIdForSession requires the transaction lock
// to be held, and the tserver must get no session lock release for them.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyCreateIndexSucceeds) {
  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(0)));
  ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 42"));
  ASSERT_OK(conn.Execute("CREATE INDEX test_v_idx ON test(v)"));
  ASSERT_NO_FATALS(CheckIndex(conn, 10));
}

INSTANTIATE_TEST_SUITE_P(
    PromoteLegacyTxnNode, PgObjectLocksTestLegacyTxnVsNewDdl, ::testing::Bool(),
    ::testing::PrintToStringParamName());

// A writer without global object locks that rolls back must release its locks, as one that commits
// does. Otherwise a DDL with global object locks keeps waiting for a transaction that has ended.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, LegacyWriterReleasesLocksAtRollback) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(legacy_conn.Execute("UPDATE test SET v = 1 WHERE k = 1"));

  ASSERT_NO_FATALS(PromoteForDdl());
  auto alter_future = std::async(std::launch::async, [&]() -> Status {
    auto ddl_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return ddl_conn.Execute("ALTER TABLE test ADD COLUMN v2 INT");
  });
  // The legacy writer holds its lock, so the ALTER waits until the ROLLBACK releases it.
  ASSERT_NO_FATALS(WaitForWaitingLock("test", "AccessExclusiveLock"));
  ASSERT_EQ(alter_future.wait_for(0s), std::future_status::timeout);
  ASSERT_OK(legacy_conn.Execute("ROLLBACK"));
  ASSERT_OK(alter_future.get());
}

// A table rewrite bumps the catalog version as a non-breaking change, so no catalog version check
// stops a transaction without global object locks that read the table before it. Only that reader's
// local lock makes a rewrite with global object locks wait. Without the wait, the reader's next new
// lock refreshes its catalog cache, and it reads the rewritten table at its old snapshot, where the
// table is empty.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, TableRewriteWaitsForLegacyReader) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
    ASSERT_OK(conn.Execute("CREATE TABLE other(k INT PRIMARY KEY)"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);

  ASSERT_NO_FATALS(PromoteForDdl());
  auto alter_future = std::async(std::launch::async, [&]() -> Status {
    auto ddl_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return ddl_conn.Execute("ALTER TABLE test ALTER COLUMN v TYPE BIGINT");
  });
  ASSERT_NO_FATALS(WaitForWaitingLock("test", "AccessExclusiveLock"));

  // A new lock refreshes the reader's catalog cache; the table it then reads is unchanged.
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM other")), 0);
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_EQ(alter_future.wait_for(0s), std::future_status::timeout);
  ASSERT_OK(legacy_conn.Execute("COMMIT"));
  ASSERT_OK(alter_future.get());
}

// A DDL in a transaction without global object locks runs as an autonomous DDL, in a separate DDL
// transaction of the same session, which takes no object locks. Its end must leave the locks of
// the session's transaction alone. Releasing locks for it would unregister the session's lock owner
// and drop the local locks that the transaction took through shared memory, so a table rewrite with
// global object locks would not wait for the reader.
TEST_P(PgObjectLocksTestLegacyTxnVsNewDdl, AutonomousDdlKeepsLegacyTxnLocks) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(legacy_conn.Execute("CREATE TABLE other(k INT PRIMARY KEY)"));

  ASSERT_NO_FATALS(PromoteForDdl());
  auto alter_future = std::async(std::launch::async, [&]() -> Status {
    auto ddl_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
    return ddl_conn.Execute("ALTER TABLE test ALTER COLUMN v TYPE BIGINT");
  });
  ASSERT_NO_FATALS(WaitForWaitingLock("test", "AccessExclusiveLock"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_EQ(alter_future.wait_for(0s), std::future_status::timeout);
  ASSERT_OK(legacy_conn.Execute("COMMIT"));
  ASSERT_OK(alter_future.get());
}

// With the LISTEN/NOTIFY tablet present, a load balancer leader move right after the rewrite brings
// the new catalog version to the reader early, and it reads the empty new table.
class PgObjectLocksTestMixModeDuringPromotionNoListenNotify
    : public PgObjectLocksTestMixModeDuringPromotion {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTestMixModeDuringPromotion::UpdateMiniClusterOptions(opts);
    opts->extra_master_flags.emplace_back("--ysql_yb_enable_listen_notify=false");
  }
};

// An autonomous DDL takes no object locks, so nothing makes it wait for a reader without global
// object locks, which reads the latest catalog after its next new lock. A table rewrite then leaves
// the reader's snapshot older than the new table. The reader must get an error or the rows it saw
// before, never the empty new table.
// TODO(#36687): Enable once a DDL that takes no object locks cannot rewrite a table under a reader
// that refreshes its catalog mid-transaction. Since f23c0ff6d80 a reader without global object
// locks refreshes this way too, so it can return 0 rows for the 10-row table (wrong result).
TEST_F_EX(PgObjectLocksTestMixModeDuringPromotion,
          YB_DISABLE_TEST(LegacyRewriteNeverEmptiesLegacyReader),
          PgObjectLocksTestMixModeDuringPromotionNoListenNotify) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
    ASSERT_OK(conn.Execute("CREATE TABLE other(k INT PRIMARY KEY)"));
  }

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);

  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<std::string>(
      "SHOW yb_enable_global_object_locking_infra")), "off");
  ASSERT_OK(ddl_conn.Execute("ALTER TABLE test ALTER COLUMN v TYPE BIGINT"));

  // A new lock refreshes the reader's catalog cache.
  ASSERT_EQ(ASSERT_RESULT(legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM other")), 0);
  auto count = legacy_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test");
  LOG(INFO) << "Legacy reader after the rewrite: " << AsString(count);
  if (count.ok()) {
    ASSERT_EQ(*count, 10);
  }
  ASSERT_OK(legacy_conn.Execute("ROLLBACK"));
}

// A CREATE INDEX takes a session lock on the table, then runs each phase in its own transaction,
// and releases the lock in the last one. Started without global object locks, it does not send the
// session lock. The statement keeps the infra flag value of its first transaction, so even if the
// flag is promoted between phases, the release still runs without global object locks and PG does
// not send it. Sending it would make the tserver reject the release of a session lock it never got,
// and the backend would FATAL.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, LegacyCreateIndexAcrossPromotion) {
  auto* ts1 = cluster_->tablet_server(0);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 42"));
  }

  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_test_block_index_phase", "indisready"));
  LogWaiter blocked(ts1, "blocking index state change indisready=true");
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto create_index_future = std::async(std::launch::async, [&ddl_conn]() {
    return ddl_conn.Execute("CREATE INDEX test_v_idx ON test(v)");
  });
  ASSERT_OK(blocked.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->SetFlag(
        cluster_->tablet_server(i), "ysql_yb_enable_global_object_locking_infra", "true"));
  }
  auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(LoggedWaitFor(
      [&observer]() -> Result<bool> {
        return VERIFY_RESULT(observer.FetchRow<std::string>(
                   "SHOW yb_enable_global_object_locking_infra")) == "on";
      },
      MonoDelta::FromSeconds(kTimeMultiplier * 60), "promotion to reach the backends"));
  ASSERT_OK(cluster_->SetFlag(ts1, "ysql_yb_test_block_index_phase", "none"));

  ASSERT_OK(create_index_future.get());
  ASSERT_OK(ddl_conn.Fetch("SELECT 1"));
  ASSERT_OK(ddl_conn.Fetch("SELECT yb_index_check('test_v_idx'::regclass)"));
}

// A legacy DDL reads the catalog in its DDL transaction, at that transaction's read time. If it
// refreshed its catalog cache when PG acquires a lock, it would refill entries from before a DDL
// that committed meanwhile, record the new catalog version, and keep the stale entries after it
// ends. So it takes no locks and does not refresh. An event trigger holds the legacy DDL open
// before it reads p, while another node adds a column to p.
TEST_F(PgObjectLocksTestMixModeDuringPromotion, LegacyDdlLeavesNoStaleCatalogEntry) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE p(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE FUNCTION slow_ddl() RETURNS event_trigger LANGUAGE plpgsql AS $$$$ BEGIN "
        "IF current_setting('test.slow', true) = 'on' THEN PERFORM pg_sleep($0); END IF; "
        "END $$$$", 30 * kTimeMultiplier));
    ASSERT_OK(conn.Execute(
        "CREATE EVENT TRIGGER slow_ddl ON ddl_command_start EXECUTE FUNCTION slow_ddl()"));
  }
  WaitForCatalogVersionToPropagate();

  auto legacy_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(legacy_conn.Execute("SET test.slow = 'on'"));
  auto create_future = std::async(std::launch::async, [&legacy_conn]() {
    return legacy_conn.Execute("CREATE TABLE c (LIKE p)");
  });
  auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(LoggedWaitFor([&observer]() -> Result<bool> {
    auto sleeping = observer.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM pg_stat_activity"
        " WHERE query = 'CREATE TABLE c (LIKE p)' AND wait_event = 'PgSleep'");
    if (!sleeping.ok()) {
      LOG(INFO) << "pg_stat_activity: " << sleeping.status();
      return false;
    }
    return *sleeping > 0;
  }, 30s * kTimeMultiplier, "the CREATE TABLE to sleep in the event trigger"));
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    ASSERT_OK(conn.Execute("ALTER TABLE p ADD COLUMN w INT"));
  }
  // The ALTER must commit while the CREATE TABLE is still held in the trigger, or the CREATE
  // TABLE never reads p from before it and the check below passes either way.
  ASSERT_EQ(create_future.wait_for(0s), std::future_status::timeout);
  // The outcome of the CREATE TABLE does not matter here. Today it fails in the event trigger
  // with XX000 "plancache reference ... is not owned by resource owner". TODO(#30540)
  LOG(INFO) << "CREATE TABLE: " << create_future.get();
  ASSERT_OK(legacy_conn.Execute("SET test.slow = 'off'"));
  ASSERT_OK(legacy_conn.Fetch("SELECT w FROM p"));
}

// Tests for #34673 that need the C++ harness: with ysql_enable_concurrent_ddl off, the database DDL
// lock can close a deadlock cycle, and the detector aborts either transaction; and a DDL in another
// database does not wait for the lock. The other tests of the flag are in the isolation spec
// yb.orig.concurrent_ddl_disabled.
class PgObjectLocksTestConcurrentDdlDisabled : public PgObjectLocksTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_enable_concurrent_ddl=false");
    // The deadlock tests rely on the detector. Probe often, so that a cycle the first probe misses
    // is still found well before the statement timeout.
    opts->extra_tserver_flags.emplace_back(
        "--transaction_deadlock_detection_interval_usec=5000000");
  }
};

// With ysql_enable_concurrent_ddl off, transaction A writes t and then runs a DDL, which waits on
// the database DDL lock that transaction B holds, while B's DDL on t waits for A's write. The
// deadlock detector must end the cycle well before the statement timeout.
TEST_F(PgObjectLocksTestConcurrentDdlDisabled, WriterThenDdlDeadlockIsDetected) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE other(k INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute("CREATE TABLE other2(k INT PRIMARY KEY)"));
  }

  auto a_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(a_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
  ASSERT_OK(a_conn.Execute("BEGIN"));
  ASSERT_OK(a_conn.Execute("INSERT INTO t VALUES (1, 1)"));

  // B takes the database lock, then waits on t for A. B's ALTER runs in the background: it blocks
  // until the cycle is broken, and A's DDL has to run meanwhile to close the cycle.
  auto b_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(b_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
  ASSERT_OK(b_conn.Execute("BEGIN"));
  ASSERT_OK(b_conn.Execute("ALTER TABLE other ADD COLUMN c INT"));
  auto b_future = std::async(std::launch::async, [&b_conn]() {
    return b_conn.Execute("ALTER TABLE t ADD COLUMN c INT");
  });
  auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(LoggedWaitFor([&observer]() -> Result<bool> {
    auto waiting = observer.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM pg_locks WHERE NOT granted AND mode = 'AccessExclusiveLock'"
        " AND relation = 't'::regclass");
    return waiting.ok() && *waiting > 0;
  }, 30s * kTimeMultiplier, "B's ALTER to wait on t"));

  // Any tserver can log the deadlock abort, so watch all of them.
  std::vector<ExternalDaemon*> tservers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    tservers.push_back(cluster_->tablet_server(i));
  }
  LogWaiter deadlock_log(tservers, "aborted due to a deadlock");
  // A's DDL waits on the database lock that B holds.
  const auto a_status = a_conn.Execute("ALTER TABLE other2 ADD COLUMN c INT");
  ASSERT_OK(deadlock_log.WaitFor(30s * kTimeMultiplier));
  // The detector aborts one of the two transactions, either one. The victim's connection is not
  // used again: its backend can exit with a FATAL (#35856). The other transaction is ended here,
  // so that neither the victim's lock request nor the cluster's shutdown waits on it.
  if (a_status.ok()) {
    ASSERT_OK(a_conn.Execute("ROLLBACK"));
  }
  const auto b_status = b_future.get();
  if (b_status.ok()) {
    ASSERT_OK(b_conn.Execute("ROLLBACK"));
  }
  LOG(INFO) << "A's ALTER: " << a_status << ", B's ALTER: " << b_status;
  ASSERT_NE(a_status.ok(), b_status.ok());
}

// With ysql_enable_concurrent_ddl off, a DDL transaction holds the database DDL lock and then waits
// on t, which a CREATE INDEX holds across its phases, while a later CREATE INDEX phase waits for
// the database lock after its wait for lockers. The deadlock detector must end the cycle well
// before the statement timeout.
TEST_F(PgObjectLocksTestConcurrentDdlDisabled, CreateIndexAndDdlHolderDeadlockIsDetected) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 100), 0"));
    ASSERT_OK(conn.Execute("CREATE TABLE other(k INT PRIMARY KEY)"));
  }
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_disable_wait_for_backends_catalog_version", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "true"));

  LogWaiter pause_log(ts1, "Pausing due to flag TEST_pause_wait_for_lockers");
  auto index_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(index_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
  auto index_future = std::async(std::launch::async, [&index_conn]() {
    return index_conn.Execute("CREATE INDEX t_v ON t(v)");
  });
  // Unpause on early failure, or index_future's destructor waits for the paused CREATE INDEX.
  auto unpause = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"),
        "Failed to unpause CREATE INDEX");
  });
  ASSERT_OK(pause_log.WaitFor(30s * kTimeMultiplier));

  // Takes the database lock, then waits on t for the CREATE INDEX.
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(ddl_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
  ASSERT_OK(ddl_conn.Execute("BEGIN"));
  ASSERT_OK(ddl_conn.Execute("ALTER TABLE other ADD COLUMN c INT"));
  auto alter_future = std::async(std::launch::async, [&ddl_conn]() {
    return ddl_conn.Execute("ALTER TABLE t ADD COLUMN c INT");
  });
  auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(LoggedWaitFor([&observer]() -> Result<bool> {
    auto waiting = observer.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM pg_locks WHERE NOT granted AND mode = 'AccessExclusiveLock'"
        " AND relation = 't'::regclass");
    return waiting.ok() && *waiting > 0;
  }, 30s * kTimeMultiplier, "the ALTER to wait on t"));

  // Any tserver can log the deadlock abort, so watch all of them.
  std::vector<ExternalDaemon*> tservers;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    tservers.push_back(cluster_->tablet_server(i));
  }
  LogWaiter deadlock_log(tservers, "aborted due to a deadlock");
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"));
  ASSERT_OK(deadlock_log.WaitFor(30s * kTimeMultiplier));
  const auto index_status = index_future.get();
  const auto alter_status = alter_future.get();
  LOG(INFO) << "CREATE INDEX: " << index_status << ", ALTER TABLE t: " << alter_status;
  // The detector aborts one of the two transactions, either one, and the other goes on. When it
  // aborts the DDL transaction, its backend can exit with a FATAL (#35856), so the test does not
  // use that connection again.
  ASSERT_NE(index_status.ok(), alter_status.ok());
  if (alter_status.ok()) {
    ASSERT_OK(ddl_conn.Execute("COMMIT"));
  }
}

// With ysql_enable_concurrent_ddl off, the DDL lock is per database: while a transaction holds it
// in one database, a DDL in another database does not wait. The isolation spec cannot cover this,
// since isolationtester connects every session to the same database.
TEST_F(PgObjectLocksTestConcurrentDdlDisabled, DdlInOtherDatabaseDoesNotWait) {
  auto* ts1 = cluster_->tablet_server(0);
  {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    ASSERT_OK(conn.Execute("CREATE TABLE a(k INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute("CREATE DATABASE other_db"));
  }

  auto holder_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(holder_conn.Execute("BEGIN"));
  ASSERT_OK(holder_conn.Execute("ALTER TABLE a ADD COLUMN v INT"));

  // A wait on the holder would end in this timeout, since the holder commits only afterwards.
  auto other_db_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTsForDB(*ts1, "other_db"));
  ASSERT_OK(other_db_conn.ExecuteFormat("SET statement_timeout = '$0s'", 60 * kTimeMultiplier));
  ASSERT_OK(other_db_conn.Execute("CREATE TABLE y(k INT PRIMARY KEY)"));

  ASSERT_OK(holder_conn.Execute("COMMIT"));
}

// Tests for turning global object locks, then table locks, off on a running cluster (#37326).
//
// Neither flag is a runtime flag, so each takes a rolling restart. In the first,
// disable_global_object_locks is turned on one node at a time: nodes not yet restarted take
// global object locks; on restarted nodes each DDL runs in a separate transaction and no statement
// takes an object lock stronger than ROW EXCLUSIVE. In the second,
// enable_object_locking_for_table_locks is turned off: restarted nodes take no object locks at all.
// A DDL on any node must not miss a write from a transaction on another.
class PgObjectLocksTestGlobalLocksRollingRestart : public PgObjectLocksTestMixModeDuringPromotion {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTestMixModeDuringPromotion::UpdateMiniClusterOptions(opts);
    // After a restart, elections and leader rebalancing move status tablet leaders, which drops the
    // deadlock detector's wait-for edges until the next full report (60s by default).
    opts->extra_tserver_flags.emplace_back("--send_wait_for_report_interval_ms=1000");
  }

  void PromoteAll() {
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      ASSERT_OK(cluster_->SetFlag(
          cluster_->tablet_server(i), "ysql_yb_enable_global_object_locking_infra", "true"));
    }
  }

  // Restarts ts with flags, keeping the infra AutoFlag promoted. The flags replace the fixture's
  // stored ones because flags passed to Restart come first on the command line, so the fixture's
  // values would win.
  void RestartWithFlags(ExternalTabletServer* ts, std::vector<std::string> flags) {
    flags.push_back("--ysql_yb_enable_global_object_locking_infra=true");
    for (const auto& flag : flags) {
      const auto eq = flag.find('=');
      const auto name = flag.substr(2, eq - 2);
      ts->RemoveExtraFlag(name);
      ts->AddExtraFlag(name, flag.substr(eq + 1));
    }
    ts->Shutdown();
    ASSERT_OK(ts->Restart());
    ASSERT_OK(LoggedWaitFor(
        [this, ts]() -> Result<bool> { return LibPqTestBase::ConnectToTs(*ts).ok(); },
        MonoDelta::FromSeconds(kTimeMultiplier * 60), "restarted tserver to accept connections"));
    ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("ysql_yb_enable_global_object_locking_infra")), "true");
  }

  // The state a node is in after the first rolling restart.
  void RestartWithGlobalLocksOff(ExternalTabletServer* ts) {
    ASSERT_NO_FATALS(RestartWithFlags(ts, {"--disable_global_object_locks=true"}));
    ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("disable_global_object_locks")), "true");
    ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("enable_object_locking_for_table_locks")), "true");
  }

  // The state a node is in after the second rolling restart. Table locks off needs concurrent and
  // transactional DDL off too.
  void RestartWithTableLocksOff(ExternalTabletServer* ts) {
    std::vector<std::string> flags;
    ToggleDDLMode(flags, /* use_legacy = */ true);
    ASSERT_NO_FATALS(RestartWithFlags(ts, std::move(flags)));
    ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("enable_object_locking_for_table_locks")), "false");
  }

  // Starts CREATE INDEX test_v_idx on ts and returns once it has committed the index with
  // indislive=true, just before it waits for writers. A fixed wait could end before the CREATE
  // INDEX even starts.
  Result<std::future<Status>> StartCreateIndexUpToWait(ExternalTabletServer* ts) {
    RETURN_NOT_OK(cluster_->SetFlag(ts, "ysql_yb_test_block_index_phase", "indisready"));
    LogWaiter blocked(ts, "blocking index state change indisready=true");
    auto create_index_future = std::async(std::launch::async, [this, ts]() -> Status {
      auto conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts));
      return conn.Execute("CREATE INDEX test_v_idx ON test(v)");
    });
    const auto blocked_status = blocked.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 60));
    RETURN_NOT_OK(cluster_->SetFlag(ts, "ysql_yb_test_block_index_phase", "none"));
    RETURN_NOT_OK(blocked_status);
    return create_index_future;
  }

  void CreateTestTable(ExternalTabletServer* ts) {
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts));
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  void CheckIndex(PGConn& conn, int64_t expected_rows_with_v_42) {
    ASSERT_OK(conn.Fetch("SELECT yb_index_check('test_v_idx'::regclass)"));
    ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM test WHERE v = 42")), expected_rows_with_v_42);
    ASSERT_OK(conn.Execute("SET enable_seqscan = on"));
  }

  // A transaction refreshes its catalog cache on a new lock only up to the catalog version its node
  // has heard of. Waits until ts has heard of the latest one, so that its next lock sees the DDL.
  void WaitForCatalogVersionOn(ExternalTabletServer* ts) {
    auto observer = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts));
    const auto latest_version =
        ASSERT_RESULT(observer.FetchRow<int64_t>("SELECT yb_catalog_version()"));
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return VERIFY_RESULT(observer.FetchRow<int64_t>(
          "SELECT catalog_version FROM pg_stat_activity WHERE pid = pg_backend_pid()")) >=
          latest_version;
    }, 30s * kTimeMultiplier, "the writer's node to hear of the DDL's catalog version"));
  }

  // A CREATE INDEX on ddl_ts and a transaction on writer_ts that starts before it. The index must
  // end up consistent with the table.
  // - write_before_ddl: the transaction updates a row before the CREATE INDEX starts. The CREATE
  //   INDEX must wait for its commit, or backfill reads the old value and the index keeps it
  //   (#37355).
  // - Otherwise the transaction reads before the CREATE INDEX starts and inserts while it runs. A
  //   transaction that takes object locks refreshes its catalog cache on the insert's new lock,
  //   sees the index and writes its entry. One on a node with table locks off does not refresh
  //   mid-transaction, so the tablet rejects its insert with a schema version mismatch, as before
  //   object locking.
  void CheckCreateIndexWithWriter(
      ExternalTabletServer* ddl_ts, ExternalTabletServer* writer_ts, bool write_before_ddl,
      bool writer_takes_object_locks = true) {
    auto writer_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*writer_ts));
    ASSERT_OK(writer_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
    if (write_before_ddl) {
      ASSERT_OK(writer_conn.Execute("UPDATE test SET v = 42 WHERE k = 1"));
      auto create_index_future = ASSERT_RESULT(StartCreateIndexUpToWait(ddl_ts));
      const auto create_index_waited =
          create_index_future.wait_for(3s * kTimeMultiplier) == std::future_status::timeout;
      ASSERT_OK(writer_conn.Execute("COMMIT"));
      ASSERT_TRUE(create_index_waited);
      ASSERT_OK(create_index_future.get());
    } else {
      ASSERT_EQ(ASSERT_RESULT(writer_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
      auto create_index_future = ASSERT_RESULT(StartCreateIndexUpToWait(ddl_ts));
      ASSERT_NO_FATALS(WaitForCatalogVersionOn(writer_ts));
      const auto insert_status = writer_conn.Execute("INSERT INTO test VALUES (100, 42)");
      if (!writer_takes_object_locks) {
        ASSERT_STR_CONTAINS(insert_status.ToString(), "schema version mismatch");
        ASSERT_OK(writer_conn.Execute("ROLLBACK"));
        ASSERT_OK(create_index_future.get());
        auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ddl_ts));
        ASSERT_NO_FATALS(CheckIndex(conn, 0));
        return;
      }
      ASSERT_OK(insert_status);
      ASSERT_OK(writer_conn.Execute("COMMIT"));
      ASSERT_OK(create_index_future.get());
    }
    auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ddl_ts));
    ASSERT_NO_FATALS(CheckIndex(conn, 1));
  }
};

// A lock stronger than ROW EXCLUSIVE on a node with global object locks off takes no object lock
// at all; only that node's PG lock table records it. So a reader on another node does not wait.
TEST_F(PgObjectLocksTestGlobalLocksRollingRestart, StrongLockIsNotGlobal) {
  ASSERT_NO_FATALS(PromoteAll());
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_NO_FATALS(CreateTestTable(ts1));
  ASSERT_NO_FATALS(RestartWithGlobalLocksOff(ts2));

  auto locker_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(locker_conn.Execute("BEGIN"));
  ASSERT_OK(locker_conn.Execute("LOCK TABLE test IN ACCESS EXCLUSIVE MODE"));

  // A read that waited on the lock would fail with a statement timeout.
  auto reader_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(reader_conn.ExecuteFormat("SET statement_timeout = '$0s'", 30 * kTimeMultiplier));
  ASSERT_EQ(ASSERT_RESULT(reader_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(locker_conn.Execute("COMMIT"));
}

// With global object locks off, a DDL runs in a separate transaction even inside a transaction
// block, although ysql_yb_ddl_transaction_block_enabled is on: a ROLLBACK leaves the table behind.
TEST_F(PgObjectLocksTestGlobalLocksRollingRestart, DdlIsNotTransactional) {
  ASSERT_NO_FATALS(PromoteAll());
  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_NO_FATALS(RestartWithGlobalLocksOff(ts2));
  ASSERT_EQ(ASSERT_RESULT(ts2->GetFlag("ysql_yb_ddl_transaction_block_enabled")), "true");

  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM pg_class WHERE relname = 't'")), 1);
}

// The first rolling restart: ts2 has global object locks off and ts1 still takes them. A DDL runs
// on one of the two nodes and a transaction that started before it on the other.
// - First parameter: the DDL runs on ts2, and the transaction on ts1. Otherwise the other way
//   round.
// - Second parameter: the transaction writes before the DDL starts. Otherwise it reads before the
//   DDL starts and writes once the DDL has started.
class PgObjectLocksTestGlobalLocksOffDdlVsWriter
    : public PgObjectLocksTestGlobalLocksRollingRestart,
      public ::testing::WithParamInterface<std::tuple<bool, bool>> {
 protected:
  void SetUpNodes() {
    ASSERT_NO_FATALS(PromoteAll());
    ts1_ = cluster_->tablet_server(0);
    ts2_ = cluster_->tablet_server(1);
    ASSERT_NO_FATALS(CreateTestTable(ts1_));
    {
      auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1_));
      ASSERT_OK(conn.Execute("CREATE TABLE parent(k INT PRIMARY KEY)"));
      ASSERT_OK(conn.Execute("CREATE TABLE child(k INT PRIMARY KEY, p INT)"));
      ASSERT_OK(conn.Execute("INSERT INTO parent VALUES (1)"));
    }
    ASSERT_NO_FATALS(RestartWithGlobalLocksOff(ts2_));
  }

  bool DdlOnGlobalLocksOffNode() const { return std::get<0>(GetParam()); }
  bool WriteBeforeDdl() const { return std::get<1>(GetParam()); }
  ExternalTabletServer* DdlTs() const { return DdlOnGlobalLocksOffNode() ? ts2_ : ts1_; }
  ExternalTabletServer* WriterTs() const { return DdlOnGlobalLocksOffNode() ? ts1_ : ts2_; }

  ExternalTabletServer* ts1_ = nullptr;
  ExternalTabletServer* ts2_ = nullptr;
};

// With the write first, a CREATE INDEX on ts1 waits for lock holders, so it waits only through the
// writer's local lock on ts2; a CREATE INDEX on ts2 takes no object locks and waits for the
// writer's backend to reach its catalog version.
TEST_P(PgObjectLocksTestGlobalLocksOffDdlVsWriter, CreateIndex) {
  ASSERT_NO_FATALS(SetUpNodes());
  ASSERT_NO_FATALS(CheckCreateIndexWithWriter(DdlTs(), WriterTs(), WriteBeforeDdl()));
}

// The transaction inserts a row with no parent; an ADD FOREIGN KEY on the other node must never add
// the constraint while that row exists.
// - Write first, ADD FOREIGN KEY on ts1: it waits for the writer's local ROW EXCLUSIVE lock on
//   ts2, then validates the committed row and fails, so the row stays and the constraint does not.
// - Write first, ADD FOREIGN KEY on ts2: it takes no object locks and does not wait. Its DDL
//   transaction does not use table locks, so the tablets abort every transaction on the table, and
//   the writer's COMMIT fails.
// - Write after the ADD FOREIGN KEY: the insert takes a new lock, refreshes its catalog cache, sees
//   the constraint and fails its check.
TEST_P(PgObjectLocksTestGlobalLocksOffDdlVsWriter, AddForeignKey) {
  ASSERT_NO_FATALS(SetUpNodes());
  constexpr auto kAddForeignKey =
      "ALTER TABLE child ADD CONSTRAINT child_p_fk FOREIGN KEY (p) REFERENCES parent(k)";
  constexpr auto kInsertOrphan = "INSERT INTO child VALUES (1, 2)";

  auto writer_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*WriterTs()));
  ASSERT_OK(writer_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  auto ddl_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*DdlTs()));
  if (WriteBeforeDdl()) {
    ASSERT_OK(writer_conn.Execute(kInsertOrphan));
    auto add_fk_future = std::async(std::launch::async, [&ddl_conn]() -> Status {
      return ddl_conn.Execute(kAddForeignKey);
    });
    if (DdlOnGlobalLocksOffNode()) {
      ASSERT_OK(add_fk_future.get());
      ASSERT_NOK(writer_conn.Execute("COMMIT"));
    } else {
      const auto add_fk_waited =
          add_fk_future.wait_for(3s * kTimeMultiplier) == std::future_status::timeout;
      ASSERT_OK(writer_conn.Execute("COMMIT"));
      ASSERT_TRUE(add_fk_waited);
      ASSERT_STR_CONTAINS(add_fk_future.get().ToString(), "violates foreign key constraint");
      ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<int64_t>(
          "SELECT COUNT(*) FROM pg_constraint WHERE conname = 'child_p_fk'")), 0);
    }
  } else {
    ASSERT_EQ(ASSERT_RESULT(writer_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM child")), 0);
    ASSERT_OK(ddl_conn.Execute(kAddForeignKey));
    ASSERT_NO_FATALS(WaitForCatalogVersionOn(WriterTs()));
    const auto insert_status = writer_conn.Execute(kInsertOrphan);
    LOG(INFO) << "Insert after the ADD FOREIGN KEY: " << insert_status;
    ASSERT_STR_CONTAINS(insert_status.ToString(), "violates foreign key constraint");
    ASSERT_OK(writer_conn.Execute("ROLLBACK"));
  }
  // Where the constraint was added, no row may violate it.
  if (ASSERT_RESULT(ddl_conn.FetchRow<int64_t>(
          "SELECT COUNT(*) FROM pg_constraint WHERE conname = 'child_p_fk'")) > 0) {
    ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM child c LEFT JOIN parent p ON c.p = p.k WHERE p.k IS NULL")), 0);
  }
}

INSTANTIATE_TEST_SUITE_P(
    FirstRollingRestart, PgObjectLocksTestGlobalLocksOffDdlVsWriter,
    ::testing::Combine(::testing::Bool(), ::testing::Bool()),
    [](const ::testing::TestParamInfo<std::tuple<bool, bool>>& info) {
      return Format("DdlOn$0_Write$1",
                    std::get<0>(info.param) ? "GlobalLocksOffNode" : "GlobalLocksNode",
                    std::get<1>(info.param) ? "First" : "AfterDdlStarts");
    });

// The second rolling restart, after every node has global object locks off: ts3 restarts with
// table locks off, so a transaction there takes no object locks. Neither node's CREATE INDEX takes
// global object locks, so each waits for all backends to reach its catalog version, including the
// other node's transaction, instead of waiting for lock holders (#37355).
// - First parameter: the CREATE INDEX runs on ts3, and the transaction on ts1. Otherwise the other
//   way round.
// - Second parameter: as in PgObjectLocksTestGlobalLocksOffDdlVsWriter.
class PgObjectLocksTestTableLocksOffCreateIndex
    : public PgObjectLocksTestGlobalLocksRollingRestart,
      public ::testing::WithParamInterface<std::tuple<bool, bool>> {};

TEST_P(PgObjectLocksTestTableLocksOffCreateIndex, CreateIndex) {
  const auto [ddl_on_table_locks_off_node, write_before_ddl] = GetParam();
  ASSERT_NO_FATALS(PromoteAll());
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts3 = cluster_->tablet_server(2);
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_NO_FATALS(RestartWithGlobalLocksOff(cluster_->tablet_server(i)));
  }
  ASSERT_NO_FATALS(CreateTestTable(ts1));
  ASSERT_NO_FATALS(RestartWithTableLocksOff(ts3));
  ASSERT_NO_FATALS(CheckCreateIndexWithWriter(
      ddl_on_table_locks_off_node ? ts3 : ts1, ddl_on_table_locks_off_node ? ts1 : ts3,
      write_before_ddl, /* writer_takes_object_locks = */ ddl_on_table_locks_off_node));
}

INSTANTIATE_TEST_SUITE_P(
    SecondRollingRestart, PgObjectLocksTestTableLocksOffCreateIndex,
    ::testing::Combine(::testing::Bool(), ::testing::Bool()),
    [](const ::testing::TestParamInfo<std::tuple<bool, bool>>& info) {
      return Format("DdlOn$0_Write$1",
                    std::get<0>(info.param) ? "TableLocksOffNode" : "TableLocksOnNode",
                    std::get<1>(info.param) ? "First" : "AfterDdlStarts");
    });

// The fast path writer runs on a node with global object locks off, which still takes local ones.
TEST_F(PgObjectLocksTestGlobalLocksRollingRestart, FastPathWriteDeadlockIsDetected) {
  ASSERT_NO_FATALS(PromoteAll());
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  ASSERT_NO_FATALS(CreateTestTable(ts1));
  ASSERT_NO_FATALS(RestartWithGlobalLocksOff(ts2));
  ASSERT_NO_FATALS(CheckFastPathWriteDeadlockIsDetected(
      *cluster_, ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1)),
      ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2))));
}

TEST_F(PgObjectLocksTest, ExclusiveLockReleaseInvalidatesCatalogCache) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  // SIGKILL could orphan a starting postgres, whose backends then crash on missing shared memory.
  ts2->Shutdown(SafeShutdown::kTrue);
  LogWaiter log_waiter(ts2, "Received new lease epoch");
  ASSERT_OK(ts2->Restart(
      ExternalMiniClusterOptions::kDefaultStartCqlProxy,
      {std::make_pair("TEST_ysql_disable_transparent_cache_refresh_retry", "true")}));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k=1", 1 /* rows */, 2 /* columns */));

  // Disable catalog cache invalidation on tserver-master heartbeat path. Set it after the tserver
  // boots up since setting it as part of initialization seems to error.
  ASSERT_OK(cluster_->SetFlag(
      ts2,
      "TEST_tserver_disable_catalog_refresh_on_heartbeat",
      "true"));

  // Release of exclusive locks of the below DDL should invalidate catalog cache on all tservers.
  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));
  // The DML should now see the updated schema and not hit a catalog cache/schema version mismatch.
  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k=1", 1 /* rows */, 3 /* columns */));
}

TEST_F(PgObjectLocksTest, ConcurrentAlterSelectFreshCache) {
  testConcurrentAlterSelect(true);
}

TEST_F(PgObjectLocksTest, ConcurrentAlterSelect) {
  testConcurrentAlterSelect(false);
}

// TODO(#36589): Flip the final assertion to expect both privileges once concurrent GRANTs on one
// relation no longer lose an update.
//
// GRANT takes no object lock that conflicts with another GRANT, and its tuple lock is a no-op with
// object locking. So s1 commits its GRANT between s2's read of the pg_class row and its write, and
// s2 writes back an ACL computed before s1's change.
TEST_F(PgObjectLocksTest, ConcurrentRepeatableReadGrantsLoseUpdate) {
  auto* ts = cluster_->tablet_server(0);
  auto setup_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts));
  ASSERT_OK(setup_conn.Execute("CREATE TABLE test1 (k INT, v INT)"));
  ASSERT_OK(setup_conn.Execute("CREATE ROLE role2"));
  ASSERT_OK(setup_conn.Execute("CREATE ROLE role3"));

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts));
  // Long enough for s1's GRANT to commit while s2 is between its read and its write.
  const auto delay_ms = 10000 * kTimeMultiplier;
  ASSERT_OK(conn2.ExecuteFormat("SET yb_test_delay_relation_grant_update_ms = $0", delay_ms));

  LogWaiter s2_paused(ts, Format("sleeping for $0 ms before updating relacl", delay_ms));
  Status s2_status;
  std::atomic<bool> s2_done{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn2, &s2_status, &s2_done] {
    s2_status = conn2.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ");
    if (s2_status.ok()) {
      s2_status = conn2.Execute("GRANT UPDATE ON TABLE test1 TO role3");
    }
    if (s2_status.ok()) {
      s2_status = conn2.Execute("COMMIT");
    }
    s2_done = true;
  });

  ASSERT_OK(s2_paused.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  ASSERT_OK(conn1.Execute("GRANT SELECT ON TABLE test1 TO role2"));
  // s1 must finish inside s2's pause, or this run did not exercise the race.
  ASSERT_FALSE(s2_done.load()) << "s2 resumed before s1 finished; raise the delay";
  thread_holder.JoinAll();
  ASSERT_OK(s2_status);

  const auto relacl = ASSERT_RESULT(setup_conn.FetchRow<std::string>(
      "SELECT relacl::text FROM pg_class WHERE relname = 'test1'"));
  ASSERT_STR_CONTAINS(relacl, "role3=w/");
  ASSERT_STR_NOT_CONTAINS(relacl, "role2=r/");
}

// Uses a longer YSQL operation lease TTL. On oversubscribed hosts a transient stall of the tserver
// lease refresher can otherwise expire the lease and kill an in-flight PG backend mid-statement.
class PgObjectLocksTestLongLease : public PgObjectLocksTest {
 protected:
  uint64_t MasterYSQLLeaseTTLMilli() const override {
    return 20 * 1000;
  }
};

TEST_F_EX(PgObjectLocksTest, BackfillIndexSanityTest, PgObjectLocksTestLongLease) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test select generate_series(1, 100000)"));
  ASSERT_OK(cluster_->SetFlag(
      ts2,
      "TEST_tserver_disable_catalog_refresh_on_heartbeat",
      "true"));

  ASSERT_OK(conn1.Execute("CREATE INDEX test_k ON test(k)"));

  std::string select_query = "SELECT * FROM test WHERE k=1";
  auto analyze_query = Format("EXPLAIN ANALYZE $0", Format(select_query));
  auto values = ASSERT_RESULT(conn2.FetchRows<std::string>(analyze_query));
  const auto index_only_scan_test = "Index Only Scan using test_k on test";
  const auto index_cond_text = "Index Cond: (k = 1)";
  bool found_index_only_scan = false;
  bool found_index_cond = false;
  for (const auto& value : values) {
    if (value.find(index_only_scan_test) != std::string::npos) {
      found_index_only_scan = true;
    } else if (value.find(index_cond_text) != std::string::npos) {
      found_index_cond = true;
    }
  }
  ASSERT_TRUE(found_index_only_scan && found_index_cond)
      << "Expected following text - \n"
      << "1. " << index_only_scan_test << "\n"
      << "2. " << index_cond_text << "\n"
      << "in " << analyze_query;
  ASSERT_OK(conn2.Execute("INSERT INTO test values(200000)"));
}

// Concurrent index creation is done in 4 phases/txns (with object locking enabled) - briefly,
// creation of index table, updating index perms to indisready=true, backfill, and finally
// updating the index to indisvalid=true. At the end of the first, phase/txn a session lock
// of type ShareUpdateExclusiveLock is taken on the parent relation to prevent other schema
// changes from creeping in before the lock is taken again in the next phase(s). This test
// asserts that the session lock is honored in YB.
TEST_F(PgObjectLocksTest, ConcurrentIndexCreationTakesSessionLock) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test select generate_series(1, 10000)"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_disable_wait_for_backends_catalog_version", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_pause_wait_for_lockers", "true"));

  LogWaiter log_waiter(ts1,
                       "Pausing due to flag TEST_pause_wait_for_lockers");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&]() {
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

    // Alter should fail since it requests AccessExclusive lock on the base table, which
    // conflicts with active session lock of type ShareUpdateExclusive held by create index.
    ASSERT_OK(conn2.Execute("SET statement_timeout = '5s';"));
    ASSERT_NOK(conn2.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0"));
    // Insert would go through since RowExclusive doesn't conflict with ShareUpdateExclusive.
    ASSERT_OK(conn2.Execute("INSERT INTO test values(200000)"));

    ASSERT_OK(cluster_->SetFlagOnTServers(
        "TEST_pause_wait_for_lockers", "false"));
  });

  ASSERT_OK(conn1.Execute("CREATE INDEX test_k ON test(k)"));
  thread_holder.JoinAll();
  // Alter should go through now since the session lock should have been released.
  ASSERT_OK(conn2.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0"));
}

// All session object locks of a backend belong to one session txn. Releasing them schedules a
// lost-message retry of the release at the acquire deadline, which must not release session locks
// that a later DDL of the same backend acquired in the meantime.
TEST_F(PgObjectLocksTest, SessionLockReleaseRetryKeepsLaterSessionLocks) {
  const auto kFirstDdlTimeout = MonoDelta::FromSeconds(10 * kTimeMultiplier);
  auto* ts1 = cluster_->tablet_server(1);
  auto* ts2 = cluster_->tablet_server(2);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test_a(k INT)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test_b(k INT)"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_disable_wait_for_backends_catalog_version", "false"));

  // The statement timeout bounds the deadline of the first DDL's session lock acquire, and so
  // when the lost-message retry of its release fires.
  const auto first_ddl_start = MonoTime::Now();
  ASSERT_OK(conn1.ExecuteFormat(
      "SET statement_timeout = '$0ms'", kFirstDdlTimeout.ToMilliseconds()));
  ASSERT_OK(conn1.Execute("CREATE INDEX test_a_k ON test_a(k)"));
  ASSERT_OK(conn1.Execute("RESET statement_timeout"));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "true"));
  LogWaiter log_waiter(ts1, "Pausing due to flag TEST_pause_wait_for_lockers");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn1]() {
    ASSERT_OK(conn1.Execute("CREATE INDEX test_b_k ON test_b(k)"));
  });
  // Unpause on early failure so that the thread above finishes before thread_holder joins it.
  auto unpause = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"),
        "Failed to unpause CREATE INDEX");
  });
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  // Let the lost-message retry of the first DDL's release fire. It is scheduled at the acquire
  // deadline, i.e. statement_timeout + pg_client_extra_timeout_ms after the acquire, and the extra
  // margin covers its round trip through the master.
  SleepFor(first_ddl_start + kFirstDdlTimeout +
           MonoDelta::FromMilliseconds(FLAGS_pg_client_extra_timeout_ms) +
           MonoDelta::FromSeconds(3 * kTimeMultiplier) - MonoTime::Now());

  // The second CREATE INDEX still holds its ShareUpdateExclusive session lock on test_b.
  ASSERT_OK(conn2.Execute("SET statement_timeout = '5s'"));
  ASSERT_NOK(conn2.Execute("ALTER TABLE test_b ADD COLUMN v INT DEFAULT 0"));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"));
  thread_holder.JoinAll();
  ASSERT_OK(conn2.Execute("ALTER TABLE test_b ADD COLUMN v INT DEFAULT 0"));
}

TEST_F(PgObjectLocksTest, YB_DISABLE_TEST_IN_TSAN(SessionLocksAreReleasedOnBackendErrorsOrKill)) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test select generate_series(1, 10000)"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_disable_wait_for_backends_catalog_version", "false"));
  // Force the create index to fail so that the backend would trigger the abort path.
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_fail_wait_for_lockers", "true"));

  ASSERT_NOK(conn1.Execute("CREATE INDEX test_k ON test(k)"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_fail_wait_for_lockers", "false"));
  // Alter should go through since the backend should have released the lock on error.
  ASSERT_OK(conn2.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0"));

  // Stall the create index after acquiring the session lock and kill the backend.
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_pause_wait_for_lockers", "true"));
  LogWaiter log_waiter(ts1,
                       "Pausing due to flag TEST_pause_wait_for_lockers");
  TestThreadHolder thread_holder;
  auto conn1_pid = ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT pg_backend_pid();"));
  thread_holder.AddThreadFunctor([&]() {
    ASSERT_NOK(conn1.Execute("CREATE INDEX test_k_1 ON test(k)"));
  });
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));
  auto conn3 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));

  LOG(INFO) << "Killing pid " << conn1_pid;
  ASSERT_EQ(
      ASSERT_RESULT(
          conn3.FetchRowAsString(yb::Format("SELECT pg_terminate_backend($0);", conn1_pid))),
      "1");

  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_pause_wait_for_lockers", "false"));
  // Alter should go through since the tserver cleans up locks of expired backends.
  ASSERT_OK(conn2.Execute("ALTER TABLE test ADD COLUMN v2 INT DEFAULT 0"));
}

// Aborting the session level txn in the background while it holds session object locks terminates
// the session, which releases its session object locks.
TEST_F(PgObjectLocksTest, YB_DISABLE_TEST_IN_TSAN(SessionTerminatedOnSessionTxnAbort)) {
  auto* ts1 = cluster_->tablet_server(1);
  auto* ts2 = cluster_->tablet_server(2);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test select generate_series(1, 100)"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_disable_wait_for_backends_catalog_version", "false"));

  // Stall the create index after it acquires the session lock on the table.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "true"));
  LogWaiter pause_waiter(ts1, "Pausing due to flag TEST_pause_wait_for_lockers");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn1]() {
    ASSERT_NOK(conn1.Execute("CREATE INDEX test_k ON test(k)"));
  });
  // Unpause on early failure so that the thread above finishes before thread_holder joins it.
  auto unpause = ScopeExit([this] {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"),
        "Failed to unpause CREATE INDEX");
  });
  ASSERT_OK(pause_waiter.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  ASSERT_OK(conn2.Execute("SET yb_locks_min_txn_age='0ms'"));
  auto txn_ids = ASSERT_RESULT(conn2.FetchRows<std::string>(
      "SELECT DISTINCT ybdetails->>'transactionid' FROM pg_locks WHERE granted AND "
      "relation = 'test'::regclass AND mode = 'ShareUpdateExclusiveLock'"));
  ASSERT_FALSE(txn_ids.empty());

  LogWaiter abort_waiter(ts1, "was aborted, terminating the session");
  for (const auto& txn_id : txn_ids) {
    LOG(INFO) << "Cancelling txn " << txn_id << ": " << ASSERT_RESULT(conn2.FetchRow<bool>(
        Format("SELECT yb_cancel_transaction('$0')", txn_id)));
  }
  ASSERT_OK(abort_waiter.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_wait_for_lockers", "false"));
  thread_holder.JoinAll();
  // Alter should go through since the terminated session's locks are released once its backend is
  // gone.
  ASSERT_OK(conn2.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0"));
}

TEST_F(PgObjectLocksTest, ReleaseExpiredLocksInvalidatesCatalogCache) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  ts2->Shutdown();
  {
    LogWaiter log_waiter(ts2, "Received new lease epoch");
    ASSERT_OK(ts2->Restart(
        ExternalMiniClusterOptions::kDefaultStartCqlProxy,
        {std::make_pair("TEST_ysql_disable_transparent_cache_refresh_retry", "true")}));
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  }

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k=1", 1 /* rows */, 2 /* columns */));

  ASSERT_OK(cluster_->SetFlag(
      ts2,
      "TEST_tserver_disable_catalog_refresh_on_heartbeat",
      "true"));
  auto master_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(
      master_leader,
      "TEST_disable_release_object_locks_on_ddl_verification",
      "true"));

  {
    LogWaiter log_waiter(ts2, "Invalidating PgTableCache with filter=");
    ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));
    ts1->Shutdown();
    ASSERT_OK(log_waiter.WaitFor(2s * kTimeMultiplier * kDefaultMasterYSQLLeaseTTLMilli));
  }
  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k=1", 1 /* rows */, 3 /* columns */));
  ASSERT_OK(ts1->Restart());
}

TEST_F(PgObjectLocksTest, CreateIndexWaitsForInProgressWriteTxn) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (0,0)"));

  LogWaiter log_waiter(ts1, "to wait-for-lockers tracker");
  ASSERT_OK(cluster_->SetFlag(
      ts1,
      "TEST_pause_wait_for_lockers",
      "true"));
  auto status_future = std::async(std::launch::async, [&]() {
    auto conn2 = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    return conn2.Execute("CREATE INDEX idx on test(v)");
  });
  ASSERT_OK(conn1.Execute("BEGIN"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (1,1)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (2,2)"));
  ASSERT_OK(cluster_->SetFlag(
      ts1,
      "vmodule",
      "object_lock_manager*=1"));
  ASSERT_OK(cluster_->SetFlag(
      ts1,
      "TEST_pause_wait_for_lockers",
      "false"));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  ASSERT_OK(cluster_->SetFlag(
      ts1,
      "vmodule",
      "object_lock_manager*=0"));
  bool create_index_waits_for_in_progress_txn = true;
  if (status_future.wait_for(3s * kTimeMultiplier) == std::future_status::ready) {
    LOG(WARNING) << "CREATE INDEX didn't wait for in progress transaction";
    create_index_waits_for_in_progress_txn = false;
  }
  ASSERT_OK(conn1.Execute("COMMIT"));
  ASSERT_EQ(status_future.wait_for(30s * kTimeMultiplier), std::future_status::ready);

  auto values = ASSERT_RESULT(
      conn1.FetchRows<std::string>("EXPLAIN SELECT * FROM test WHERE v=1"));
  const auto scan_type_index_only = "Index Scan using idx on test";
  bool is_index_only_scan = false;
  for (const auto& value : values) {
    if (value.find(scan_type_index_only) != std::string::npos) {
      is_index_only_scan = true;
    }
  }
  ASSERT_TRUE(is_index_only_scan);
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test WHERE v=2")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test WHERE v=1")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test WHERE v=0")), 1);
  ASSERT_TRUE(create_index_waits_for_in_progress_txn);
}

TEST_F(PgObjectLocksTest, WaitForLockersSeesFastpathDmlLocks) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (0, 0)"));

  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "backfill"));
  LogWaiter log_waiter_block(ts2, "blocking concurrent index backfill");
  auto create_index_future = std::async(std::launch::async, [&]() {
    auto conn2 = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    return conn2.Execute("CREATE INDEX idx ON test(v)");
  });
  CancelableScopeExit cleanup([&]() {
    WARN_NOT_OK(
        cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"),
        "Failed to unblock CREATE INDEX");
  });
  ASSERT_OK(log_waiter_block.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  ASSERT_OK(conn1.Execute("BEGIN"));
  ASSERT_OK(conn1.Execute("UPDATE test SET v = 1 WHERE k = 0"));

  ASSERT_OK(cluster_->SetFlag(ts1, "vmodule", "object_lock_manager*=1"));
  LogWaiter log_waiter_conflict(ts1, "to wait-for-lockers tracker");
  cleanup.Cancel();
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_block_index_phase", "none"));
  ASSERT_OK(log_waiter_conflict.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  ASSERT_EQ(create_index_future.wait_for(3s * kTimeMultiplier), std::future_status::timeout)
      << "CREATE INDEX did not wait for the in-progress UPDATE";

  ASSERT_OK(conn1.Execute("COMMIT"));
  ASSERT_OK(create_index_future.get());
}

TEST_F(PgObjectLocksTest, RetryExclusiveLockOnTserverLeaseRefresh) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(conn2.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn2.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.Execute("LOCK TABLE test IN ACCESS SHARE MODE"));

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(
      cluster_->SetFlag(ts2, "vmodule", yb::Format("object_lock_manager=1,$0", FLAGS_vmodule)));
  LogWaiter log_waiter(ts2, "added to wait-queue");
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("LOCK TABLE test IN ACCESS EXCLUSIVE MODE");
  });
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  // The exclusive lock request should still go through and not error due to membership changes.
  ts2->Shutdown(SafeShutdown::kTrue);
  ASSERT_EQ(
      status_future.wait_for(2s * kTimeMultiplier * kDefaultMasterYSQLLeaseTTLMilli),
      std::future_status::ready);
  ASSERT_OK(status_future.get());
  ASSERT_OK(conn1.CommitTransaction());
}

// An op from a session whose host TServer just lost its YSQL lease is held on a serving TServer.
// Meanwhile the host's DML object locks are dropped with its lease, so master grants a conflicting
// lock to another session, carrying a new lease epoch floor for the host.  On resume, the serving
// TServer must refuse the op; otherwise it runs while the conflicting lock is held:
// - kWrite: held at the tablet leader past the catalog version check, before it is submitted.
// - kRead: held at the tablet leader after the read ran, before its result is returned.
// - kLockingRead: a SELECT FOR UPDATE, held at the tablet leader before its row lock intents are
//   submitted.
// - kCommit: held at the status tablet leader before the commit is submitted.
//
// Uses LOCK TABLE rather than an ALTER: DDLs bump the DocDB schema version of every table they
// touch, so a stale write to those tables is already rejected by the schema version check.
void PgObjectLocksTest::TestStaleOpRejectedUnderConflictingLock(StaleOpKind kind) {
  constexpr auto kStaleRowCountQuery = "SELECT COUNT(*) FROM t WHERE k = 100";
  std::string pause_flag;
  // EXCLUSIVE conflicts with writers but still admits reader_conn; only ACCESS EXCLUSIVE conflicts
  // with readers.
  std::string lock_mode = "EXCLUSIVE";
  switch (kind) {
    case StaleOpKind::kWrite:
      pause_flag = "TEST_pause_pgsql_user_table_write_before_submit";
      break;
    case StaleOpKind::kRead:
      pause_flag = "TEST_pause_pgsql_read_before_ysql_lease_check";
      lock_mode = "ACCESS EXCLUSIVE";
      break;
    case StaleOpKind::kLockingRead:
      pause_flag = "TEST_pause_pgsql_read_intents_before_submit";
      break;
    case StaleOpKind::kCommit:
      pause_flag = "TEST_pause_ysql_commit_before_submit";
      break;
  }

  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));

  const auto tablet_id = ASSERT_RESULT(GetSingleTabletId("t"));
  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  const auto origin_idx = (leader_idx + 1) % 3;
  auto* origin_ts = cluster_->tablet_server(origin_idx);
  auto* locker_ts = cluster_->tablet_server((leader_idx + 2) % 3);
  // Leadership of t may still move between the two non-origin tservers, and the origin's status
  // tablet may be led by either of them, so pause and watch both.
  const std::vector<ExternalDaemon*> serving_candidates = {
      cluster_->tablet_server(leader_idx), locker_ts};
  if (kind == StaleOpKind::kCommit) {
    // A status tablet led by the origin would refuse the commit because the origin's own lease is
    // not live, without reaching the lease epoch floor check.  Move such leaders off the origin.
    std::set<TabletId> status_tablets;
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      for (const auto& tablet : ASSERT_RESULT(cluster_->GetTablets(cluster_->tablet_server(i)))) {
        if (tablet.table_name() == kGlobalTransactionsTableName) {
          status_tablets.insert(tablet.tablet_id());
        }
      }
    }
    ASSERT_FALSE(status_tablets.empty());
    for (const auto& status_tablet : status_tablets) {
      if (ASSERT_RESULT(cluster_->GetTabletLeaderIndex(status_tablet)) != origin_idx) {
        continue;
      }
      ASSERT_RESULT(RunYbAdminCommand(
          Format("leader_stepdown $0 $1", status_tablet, locker_ts->uuid())));
      ASSERT_OK(WaitFor(
          [&]() -> Result<bool> {
            auto status_leader_idx = cluster_->GetTabletLeaderIndex(status_tablet);
            // No leader is reported while the new one is being elected.
            if (!status_leader_idx.ok() && status_leader_idx.status().IsNotFound()) {
              return false;
            }
            return VERIFY_RESULT(std::move(status_leader_idx)) != origin_idx;
          },
          MonoDelta::FromSeconds(30 * kTimeMultiplier),
          Format("Leader of status tablet $0 to move off the origin", status_tablet)));
    }
  }

  auto origin_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  auto locker_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*locker_ts));
  auto reader_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*locker_ts));
  // Warm the origin's table cache, so the stale op goes straight to the serving tserver.
  ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (1, 1)"));
  if (kind == StaleOpKind::kCommit) {
    ASSERT_OK(origin_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (100, 100)"));
    // Flush the insert, so that the commit is all that is left.
    ASSERT_EQ(ASSERT_RESULT(origin_conn.FetchRow<PGUint64>(kStaleRowCountQuery)), 1);
  }

  auto set_flag_on_serving_candidates =
      [&](const std::string& flag, const std::string& value) -> Status {
    for (auto* ts : serving_candidates) {
      RETURN_NOT_OK(cluster_->SetFlag(ts, flag, value));
    }
    return Status::OK();
  };
  ASSERT_OK(set_flag_on_serving_candidates("vmodule", "service_util=1,tablet_peer=1"));
  {
    LogWaiter pause_waiter(serving_candidates, Format("Pausing due to flag $0", pause_flag));
    ASSERT_OK(set_flag_on_serving_candidates(pause_flag, "true"));

    auto stale_op_future = std::async(std::launch::async, [&]() -> Status {
      switch (kind) {
        case StaleOpKind::kWrite:
          return origin_conn.Execute("INSERT INTO t VALUES (100, 100)");
        case StaleOpKind::kRead:
          return ResultToStatus(origin_conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1"));
        case StaleOpKind::kLockingRead:
          return ResultToStatus(
              origin_conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1 FOR UPDATE"));
        case StaleOpKind::kCommit:
          return origin_conn.CommitTransaction();
      }
      FATAL_INVALID_ENUM_VALUE(StaleOpKind, kind);
    });
    ASSERT_OK(pause_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));

    // Keep the origin's PG backend alive past its lease expiry, as when killing it lags, so that
    // the stale op's outcome reaches the client.
    ASSERT_OK(cluster_->SetFlag(
        origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms",
        std::to_string(30000 * kTimeMultiplier)));
    LogWaiter lease_lost_waiter(origin_ts, "Lease has expired");
    ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_tserver_enable_ysql_lease_refresh", "false"));
    ASSERT_OK(lease_lost_waiter.WaitFor(
        MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier)));

    // Granted once master expires the origin's lease and drops its DML lock.
    ASSERT_OK(locker_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(locker_conn.ExecuteFormat("LOCK TABLE t IN $0 MODE", lock_mode));

    // A locking read's row lock intents must be refused as a write, before the read runs; the check
    // after the read would refuse it too, but only once the row locks were written.
    LogWaiter rejected_waiter(
        serving_candidates,
        kind == StaleOpKind::kLockingRead ? "Refusing WRITE_OP for its YSQL lease stamp"
                                          : "Refusing YSQL op from");
    ASSERT_OK(set_flag_on_serving_candidates(pause_flag, "false"));
    ASSERT_EQ(stale_op_future.wait_for(30s * kTimeMultiplier), std::future_status::ready);
    auto stale_op_status = stale_op_future.get();
    LOG(INFO) << "Stale " << kind << " finished with: " << stale_op_status;
    ASSERT_NOK(stale_op_status)
        << "Stale " << kind << " from a tserver with an expired lease went through while a "
        << "conflicting " << lock_mode << " lock was held";
    if (kind == StaleOpKind::kWrite || kind == StaleOpKind::kCommit) {
      ASSERT_EQ(ASSERT_RESULT(reader_conn.FetchRow<PGUint64>(kStaleRowCountQuery)), 0)
          << "Stale " << kind << " from a tserver with an expired lease was applied while a "
          << "conflicting " << lock_mode << " lock was held";
    }
    ASSERT_OK(rejected_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
    ASSERT_OK(locker_conn.CommitTransaction());
  }
  ASSERT_EQ(ASSERT_RESULT(reader_conn.FetchRow<PGUint64>(kStaleRowCountQuery)), 0);

  // Regaining the lease waits for the delayed kill of the origin's backends.
  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms", "0"));
  LogWaiter new_lease_waiter(origin_ts, "Received new lease epoch");
  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(new_lease_waiter.WaitFor(MonoDelta::FromSeconds(50 * kTimeMultiplier)));
}

TEST_F(PgObjectLocksTest, StaleWriteFromExpiredLeaseRejectedUnderConflictingLock) {
  TestStaleOpRejectedUnderConflictingLock(StaleOpKind::kWrite);
}

TEST_F(PgObjectLocksTest, StaleReadFromExpiredLeaseRejectedUnderConflictingLock) {
  TestStaleOpRejectedUnderConflictingLock(StaleOpKind::kRead);
}

TEST_F(PgObjectLocksTest, StaleLockingReadFromExpiredLeaseRejectedUnderConflictingLock) {
  TestStaleOpRejectedUnderConflictingLock(StaleOpKind::kLockingRead);
}

TEST_F(PgObjectLocksTest, StaleCommitFromExpiredLeaseRejectedUnderConflictingLock) {
  TestStaleOpRejectedUnderConflictingLock(StaleOpKind::kCommit);
}

// Once its host TServer's YSQL lease is no longer live, a PG session's reads, writes and commits
// fail before they are sent, even though killing the session lags behind.
TEST_F(PgObjectLocksTest, SessionOpsFailFastAfterHostLosesLease) {
  constexpr auto kSessionLeaseError = "PG session was created under YSQL lease epoch";
  auto* origin_ts = cluster_->tablet_server(0);
  auto* other_ts = cluster_->tablet_server(1);

  auto setup_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*other_ts));
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT)"));
  auto stmt_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  auto txn_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  ASSERT_OK(stmt_conn.Execute("INSERT INTO t VALUES (1, 1)"));
  ASSERT_OK(txn_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(txn_conn.Execute("INSERT INTO t VALUES (100, 100)"));
  // Flush the insert, so that the commit is all that is left.
  ASSERT_EQ(ASSERT_RESULT(txn_conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM t WHERE k = 100")), 1);

  // Keep the origin's PG backends alive past its lease expiry, as when killing them lags.
  ASSERT_OK(cluster_->SetFlag(
      origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms",
      std::to_string(20000 * kTimeMultiplier)));
  LogWaiter lease_lost_waiter(origin_ts, "Lease has expired");
  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_tserver_enable_ysql_lease_refresh", "false"));
  ASSERT_OK(lease_lost_waiter.WaitFor(
      MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier)));

  ASSERT_NOK_STR_CONTAINS(
      stmt_conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1"), kSessionLeaseError);
  ASSERT_NOK_STR_CONTAINS(stmt_conn.Execute("INSERT INTO t VALUES (2, 2)"), kSessionLeaseError);
  ASSERT_NOK_STR_CONTAINS(txn_conn.CommitTransaction(), kSessionLeaseError);

  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms", "0"));
  LogWaiter new_lease_waiter(origin_ts, "Received new lease epoch");
  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(new_lease_waiter.WaitFor(MonoDelta::FromSeconds(40 * kTimeMultiplier)));
  // Checked only now: tablets of t led by the origin refuse all YSQL ops while its lease is lost.
  ASSERT_EQ(ASSERT_RESULT(setup_conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM t WHERE k IN (2, 100)")), 0);
}

class PgObjectLocksTestWithoutObjectLocking : public PgObjectLocksTest {
 protected:
  bool EnableTableLocks() const override {
    return false;
  }
};

// Lease epoch floors only exist with object locking, so without it a tablet leader whose YSQL lease
// lapsed keeps serving YSQL ops from other TServers' sessions, as before the lease checks existed.
TEST_F(PgObjectLocksTestWithoutObjectLocking, ServingTServerWithoutLiveLeaseServesOps) {
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));

  const auto tablet_id = ASSERT_RESULT(GetSingleTabletId("t"));
  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto* serving_ts = cluster_->tablet_server(leader_idx);
  auto* origin_ts = cluster_->tablet_server((leader_idx + 1) % 3);
  auto origin_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  // Warm the origin's table cache, so the write goes straight to the leader.
  ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (1, 1)"));

  ASSERT_OK(cluster_->SetFlag(serving_ts, "vmodule", "service_util=1"));
  LogWaiter lease_lost_waiter(serving_ts, "Lease has expired");
  ASSERT_OK(cluster_->SetFlag(serving_ts, "TEST_tserver_enable_ysql_lease_refresh", "false"));
  ASSERT_OK(lease_lost_waiter.WaitFor(
      MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier)));

  LogWaiter refused_waiter(serving_ts, "Refusing YSQL op from");
  ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (2, 2)"));
  ASSERT_EQ(ASSERT_RESULT(origin_conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 2")), 2);
  ASSERT_FALSE(refused_waiter.IsEventOccurred());

  LogWaiter new_lease_waiter(serving_ts, "Received new lease epoch");
  ASSERT_OK(cluster_->SetFlag(serving_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(new_lease_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
}

// A tablet leader B that regains its YSQL lease must not judge ops against lease epoch floors from
// before its lease gap: while B had no lease, master granted a conflicting lock with a new floor
// for host A that B never received.  B's new lease is live before its lock manager is replaced and
// bootstrapped, so a stale op from A arriving then is refused retryably, and then for good once the
// bootstrap brings back A's floor.
TEST_F(PgObjectLocksTest, ServingTServerRegainingLeaseRefusesStaleOpsUntilBootstrapped) {
  constexpr auto kWritePauseFlag = "TEST_pause_pgsql_user_table_write_before_submit";
  constexpr auto kRefreshPauseFlag = "TEST_pause_ysql_lease_refresh_after_epoch_update";
  constexpr auto kStaleRowCountQuery = "SELECT COUNT(*) FROM t WHERE k = 100";

  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));

  const auto tablet_id = ASSERT_RESULT(GetSingleTabletId("t"));
  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto* serving_ts = cluster_->tablet_server(leader_idx);
  auto* origin_ts = cluster_->tablet_server((leader_idx + 1) % 3);
  auto* locker_ts = cluster_->tablet_server((leader_idx + 2) % 3);

  auto origin_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  auto locker_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*locker_ts));
  auto reader_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*locker_ts));
  // Warm the origin's table cache, so the stale write goes straight to the leader.
  ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (1, 1)"));
  ASSERT_OK(cluster_->SetFlag(serving_ts, "vmodule", "service_util=1"));
  // Keep the origin's PG backend alive past its lease expiry, so the write's outcome reaches it.
  ASSERT_OK(cluster_->SetFlag(
      origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms",
      std::to_string(30000 * kTimeMultiplier)));
  const auto lease_expiry_timeout =
      MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier);

  LogWaiter write_pause_waiter(serving_ts, Format("Pausing due to flag $0", kWritePauseFlag));
  ASSERT_OK(cluster_->SetFlag(serving_ts, kWritePauseFlag, "true"));
  auto stale_write_future = std::async(std::launch::async, [&]() {
    return origin_conn.Execute("INSERT INTO t VALUES (100, 100)");
  });
  ASSERT_OK(write_pause_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));

  // The leader, then the origin, lose their leases.
  for (auto* ts : {serving_ts, origin_ts}) {
    LogWaiter lease_lost_waiter(ts, "Lease has expired");
    ASSERT_OK(cluster_->SetFlag(ts, "TEST_tserver_enable_ysql_lease_refresh", "false"));
    ASSERT_OK(lease_lost_waiter.WaitFor(lease_expiry_timeout));
  }

  // Granted once master expires both leases, so its floor for the origin reaches only the locker.
  ASSERT_OK(locker_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(locker_conn.Execute("LOCK TABLE t IN EXCLUSIVE MODE"));

  // The leader regains its lease, and stops right after its new lease is marked live, before its
  // lock manager is replaced and bootstrapped.
  LogWaiter refresh_pause_waiter(serving_ts, Format("Pausing due to flag $0", kRefreshPauseFlag));
  ASSERT_OK(cluster_->SetFlag(serving_ts, kRefreshPauseFlag, "true"));
  ASSERT_OK(cluster_->SetFlag(serving_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(refresh_pause_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));

  LogWaiter not_bootstrapped_waiter(serving_ts, "has not bootstrapped its object locks");
  ASSERT_OK(cluster_->SetFlag(serving_ts, kWritePauseFlag, "false"));
  ASSERT_OK(not_bootstrapped_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
  ASSERT_EQ(stale_write_future.wait_for(0s), std::future_status::timeout)
      << "Stale write should be retried while the leader cannot judge it";

  LogWaiter floor_waiter(serving_ts, "Requestor has a lease epoch");
  ASSERT_OK(cluster_->SetFlag(serving_ts, kRefreshPauseFlag, "false"));
  ASSERT_OK(floor_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
  ASSERT_EQ(stale_write_future.wait_for(30s * kTimeMultiplier), std::future_status::ready);
  auto stale_write_status = stale_write_future.get();
  LOG(INFO) << "Stale write finished with: " << stale_write_status;
  ASSERT_NOK(stale_write_status);
  ASSERT_EQ(ASSERT_RESULT(reader_conn.FetchRow<PGUint64>(kStaleRowCountQuery)), 0);
  ASSERT_OK(locker_conn.CommitTransaction());

  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_delay_ysql_lease_expiry_pg_kill_ms", "0"));
  LogWaiter new_lease_waiter(origin_ts, "Received new lease epoch");
  ASSERT_OK(cluster_->SetFlag(origin_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(new_lease_waiter.WaitFor(MonoDelta::FromSeconds(50 * kTimeMultiplier)));
}

// A tablet leader whose own YSQL lease is not live refuses YSQL ops from other TServers' sessions.
// The refusal is retryable, so the op goes through once the leader regains its lease.
TEST_F(PgObjectLocksTest, ServingTServerWithoutLiveLeaseRefusesOpsUntilLeaseReturns) {
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_load_balancing", "false"));
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));

  const auto tablet_id = ASSERT_RESULT(GetSingleTabletId("t"));
  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id));
  auto* serving_ts = cluster_->tablet_server(leader_idx);
  auto* origin_ts = cluster_->tablet_server((leader_idx + 1) % 3);
  auto origin_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*origin_ts));
  // Warm the origin's table cache, so the write goes straight to the leader.
  ASSERT_OK(origin_conn.Execute("INSERT INTO t VALUES (1, 1)"));

  ASSERT_OK(cluster_->SetFlag(serving_ts, "vmodule", "service_util=1"));
  LogWaiter lease_lost_waiter(serving_ts, "Lease has expired");
  ASSERT_OK(cluster_->SetFlag(serving_ts, "TEST_tserver_enable_ysql_lease_refresh", "false"));
  ASSERT_OK(lease_lost_waiter.WaitFor(
      MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier)));

  LogWaiter refused_waiter(serving_ts, "does not have a live YSQL lease");
  auto write_future = std::async(std::launch::async, [&]() {
    return origin_conn.Execute("INSERT INTO t VALUES (2, 2)");
  });
  ASSERT_OK(refused_waiter.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  ASSERT_EQ(write_future.wait_for(0s), std::future_status::timeout)
      << "Write refused for the serving tserver's lease should be retried, not failed";

  LogWaiter new_lease_waiter(serving_ts, "Received new lease epoch");
  ASSERT_OK(cluster_->SetFlag(serving_ts, "TEST_tserver_enable_ysql_lease_refresh", "true"));
  ASSERT_OK(new_lease_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
  ASSERT_OK(write_future.get());
  ASSERT_EQ(ASSERT_RESULT(origin_conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM t WHERE k = 2")), 1);
}

TEST_F(PgObjectLocksTest, VerifyLockTimeout) {
  constexpr int kLockTimeoutDurationMs = 3000;
  constexpr int kExtraTimeoutMs = 1000;

  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO t VALUES (1, 1)"));

  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("LOCK TABLE t IN ACCESS EXCLUSIVE MODE;"));

  ASSERT_OK(conn2.ExecuteFormat("SET lock_timeout='$0ms';", kLockTimeoutDurationMs));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  std::future<Status> conn2_lock_future = std::async(std::launch::async, [&]() -> Status {
    return conn2.Execute("LOCK TABLE t IN ACCESS EXCLUSIVE MODE;");
  });

  // Wait briefly to confirm that conn2 is actually blocking on the lock.
  ASSERT_EQ(conn2_lock_future.wait_for(
      std::chrono::seconds(1)), std::future_status::timeout);

  auto expected_timeout_ms =
      kLockTimeoutDurationMs + FLAGS_pg_client_extra_timeout_ms + kExtraTimeoutMs;
  ASSERT_EQ(conn2_lock_future.wait_for(
      std::chrono::milliseconds(expected_timeout_ms * kTimeMultiplier)), std::future_status::ready);

  // Verify the lock attempt fails with lock timeout error.
  Status result = conn2_lock_future.get();
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "canceling statement due to lock timeout");

  // Conn1 should still be able to commit
  ASSERT_OK(conn1.CommitTransaction());
}

TEST_F(PgObjectLocksTest, BootstrapLocksHasStatusTabetIdForTxns) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0"));

  ts2->Shutdown();
  {
    LogWaiter log_waiter(ts2, "BootstrapDdlObjectLocks: success");
    ASSERT_OK(ts2->Restart());
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  }

  ASSERT_OK(conn1.CommitTransaction());

  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k=1", 1 /* rows */, 3 /* columns */));
}

TEST_F(PgObjectLocksTest, TestGlobalReleaseForFailedDdlsBeforeMetadataIsSet) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1,11), 0"));

  ts2->Shutdown();
  {
    LogWaiter log_waiter(ts2, "Received new lease epoch");
    ASSERT_OK(ts2->Restart(
        ExternalMiniClusterOptions::kDefaultStartCqlProxy,
        {std::make_pair("TEST_fail_create_table_rpc", "true")}));
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  }
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode"));
  ASSERT_NOK(conn2.Execute("CREATE TABLE test_fail(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn2.RollbackTransaction());

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test_fail(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.CommitTransaction());
}

TEST_F(PgObjectLocksTest, TestSyncReleaseForGlobalLocksAndDdls) {
  testSyncReleaseForGlobalLocksAndDdls();
}

// A release whose catalog versions cannot be read is deferred, not sent without them: the DDL
// returns, but conflicting DMLs stay blocked until the release goes out with the versions.
TEST_F(PgObjectLocksTest, ReleaseWaitsForCatalogVersions) {
  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(0)));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*cluster_->tablet_server(1)));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (1, 0)"));
  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k = 1", 1 /* rows */, 2 /* columns */));

  auto* master = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(master, "TEST_fail_populate_db_catalog_info_on_release", "true"));
  ASSERT_OK(conn1.Execute("ALTER TABLE test ADD COLUMN v1 INT"));

  // The ALTER's exclusive lock is still held, so the read times out waiting for it.
  ASSERT_OK(conn2.Execute("SET statement_timeout = '3s'"));
  auto status = ResultToStatus(conn2.Fetch("SELECT * FROM test WHERE k = 1"));
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "statement timeout");
  ASSERT_OK(conn2.Execute("RESET statement_timeout"));

  ASSERT_OK(cluster_->SetFlag(master, "TEST_fail_populate_db_catalog_info_on_release", "false"));
  ASSERT_OK(conn2.FetchMatrix("SELECT * FROM test WHERE k = 1", 1 /* rows */, 3 /* columns */));
}

// Multi-node variant: verifies that pg_locks.ybdetails.blocked_by is populated for a waiting object
// lock even when the blocker, the waiter, and the observer are all on different nodes. This
// exercises the cross-node blocker aggregation in PgClientService::GetObjectLockStatus (the blocker
// holds its lock on ts0, the DDL waits there via the global lock, and the observer reads from ts2).
TEST_F(PgObjectLocksTest, TestPgLocksBlockedByForObjectLocksMultiNode) {
  auto* ts_blocker = cluster_->tablet_server(0);
  auto* ts_waiter = cluster_->tablet_server(1);
  auto* ts_observer = cluster_->tablet_server(2);

  auto setup_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts_blocker));
  ASSERT_OK(setup_conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));

  auto observer_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts_observer));
  ASSERT_OK(observer_conn.Execute("SET yb_locks_min_txn_age='0s'"));

  // Blocker on ts0 holds a ROW EXCLUSIVE lock via a write in an explicit transaction. Using a write
  // (rather than a read-only ACCESS SHARE) ensures the blocker's transaction is registered at a
  // status tablet and therefore visible in pg_locks with its transaction id.
  auto blocker_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts_blocker));
  ASSERT_OK(blocker_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(blocker_conn.Execute("INSERT INTO test VALUES (100, 100)"));

  // Waiter on ts1 issues a DDL needing ACCESS EXCLUSIVE (a global lock), which conflicts with the
  // blocker's ROW EXCLUSIVE lock held on ts0 and must wait.
  auto waiter_future = std::async(std::launch::async, [&]() -> Status {
    auto waiter_conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts_waiter));
    return waiter_conn.Execute("ALTER TABLE test ADD COLUMN v1 INT");
  });

  // Poll pg_locks from the observer (ts2) until the waiting object lock reports a blocker that is
  // also visible as a granted holder. Both facts come from independent nodes, so the waiter can
  // show up first.
  std::string blocked_by;
  bool references_blocker = false;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    const auto dump = VERIFY_RESULT(observer_conn.FetchAllAsString(
        "SELECT granted, mode, ybdetails->>'transactionid' AS txn,"
        " (ybdetails->'blocked_by')::text AS blocked_by FROM pg_locks"
        " WHERE relation = 'test'::regclass AND locktype = 'relation' ORDER BY granted"));
    LOG(INFO) << "object locks on test:\n" << dump;
    blocked_by = VERIFY_RESULT(observer_conn.FetchRow<std::string>(
        "SELECT COALESCE("
        "  (SELECT ybdetails->'blocked_by' FROM pg_locks"
        "     WHERE NOT granted AND relation = 'test'::regclass AND locktype = 'relation'"
        "       AND ybdetails->'blocked_by' IS NOT NULL"
        "     LIMIT 1), '[]'::jsonb)::text"));
    if (blocked_by == "[]" || blocked_by.empty()) {
      return false;
    }
    references_blocker = VERIFY_RESULT(observer_conn.FetchRow<bool>(
        "SELECT EXISTS ("
        "  SELECT 1 FROM pg_locks w JOIN pg_locks g"
        "    ON g.granted AND g.relation = 'test'::regclass AND g.locktype = 'relation'"
        "       AND g.ybdetails->>'transactionid' IS NOT NULL"
        "  WHERE NOT w.granted AND w.relation = 'test'::regclass AND w.locktype = 'relation'"
        "    AND w.ybdetails->'blocked_by' @> to_jsonb(g.ybdetails->>'transactionid'))"));
    return references_blocker;
  }, 60s * kTimeMultiplier, "Timed out waiting for blocked_by to reference the granted holder"));

  EXPECT_TRUE(references_blocker)
      << "blocked_by did not reference the granted holder; blocked_by=" << blocked_by;

  // Releasing the blocker should let the waiter's DDL complete.
  ASSERT_OK(blocker_conn.Execute("COMMIT"));
  ASSERT_OK(waiter_future.get());
}

YB_STRONGLY_TYPED_BOOL(DoMasterFailover);
YB_STRONGLY_TYPED_BOOL(UseExplicitLocksInsteadOfDdl);
class PgObjecLocksTestOutOfOrderMessageHandling
    : public PgObjectLocksTest,
      public ::testing::WithParamInterface<
          std::tuple<DoMasterFailover, UseExplicitLocksInsteadOfDdl>> {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->num_masters = (ShouldDoMasterFailover() ? 3 : 1);
    opts->extra_master_flags.emplace_back(
        yb::Format("--pg_client_extra_timeout_ms=$0", kPgClientExtraTimeoutMs));
    opts->extra_tserver_flags.emplace_back(
        yb::Format("--vmodule=ts_local_lock_manager=2,$0", FLAGS_vmodule));
  }

  DoMasterFailover ShouldDoMasterFailover() const {
    return std::get<0>(GetParam());
  }

  UseExplicitLocksInsteadOfDdl ShouldUseExplicitLocksInsteadOfDdl() const {
    return std::get<1>(GetParam());
  }

  static constexpr auto kPgClientExtraTimeoutMs = 2000;
};

TEST_P(PgObjecLocksTestOutOfOrderMessageHandling, TestOutOfOrderMessageHandling) {
  if (!ShouldUseExplicitLocksInsteadOfDdl()) {
    // TODO(#33361): the UseDdlForLocks variants fail with concurrent DDL enabled. Concurrent DDL
    // can no longer be turned off independently of object locking, so skip these variants until
    // the test is fixed to work in that mode.
    GTEST_SKIP() << "Skipping UseDdlForLocks variant, see #33361";
  }
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  // The test waits for the node's object lock count to reach zero within a fixed budget, and
  // TEST_block_acquires_to_simulate_out_of_order blocks every acquire on ts2, the bootstrap's too.
  ASSERT_OK(WaitForListenNotifyBootstrap());

  auto conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  LOG(INFO) << "Creating test table";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (id INT PRIMARY KEY, value TEXT);"));

  const auto kStatementTimeoutSec = 8;
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = '$0s';", kStatementTimeoutSec));

  ASSERT_OK(cluster_->SetFlag(ts2, "TEST_block_acquires_to_simulate_out_of_order", "true"));
  LogWaiter log_waiter(ts2, "Blocking acquire request to simulate out-of-order requests");

  if (!ShouldDoMasterFailover()) {
    // This will cause the master to timeout the Acquire Rpc to the tserver, and retry
    // the Acquire request to simulate out-of-order requests, along with the original blocked
    // request.
    ASSERT_OK(cluster_->SetFlagOnMasters(
      "refresh_waiter_timeout_ms", yb::Format("$0", (kStatementTimeoutSec * 1000 / 10))));
    ASSERT_OK(cluster_->SetFlagOnMasters(
        "master_ts_rpc_timeout_ms", yb::Format("$0", (kStatementTimeoutSec * 1000 / 10))));
  }

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
  auto lock_request_start = CoarseMonoClock::Now();
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    if (ShouldUseExplicitLocksInsteadOfDdl()) {
      LOG(INFO) << "Acquiring EXCLUSIVE lock on test_table using explicit locks";
      RETURN_NOT_OK(conn.Execute("LOCK TABLE test_table IN ACCESS EXCLUSIVE MODE;"));
      LOG(INFO) << "Releasing EXCLUSIVE lock on test_table";
    } else {
      LOG(INFO) << "Acquiring EXCLUSIVE lock on test_table using a DDL -- Alter Table";
      RETURN_NOT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN dummy TEXT;"));
    }
    return conn.Execute("COMMIT;");
  });

  const auto kTimeout = MonoDelta::FromSeconds(3 * kTimeMultiplier);
  ASSERT_OK(log_waiter.WaitFor(kTimeout));

  LOG(INFO) << "Have at least one Tserver blocking the acquire request";
  ASSERT_OK(cluster_->SetFlag(ts2, "TEST_block_acquires_to_simulate_out_of_order", "false"));
  LOG(INFO) << "Will no longer block acquires at TServers";

  if (ShouldDoMasterFailover()) {
    auto old_master = cluster_->GetLeaderMaster();
    LOG(INFO) << "Stepping down master leader";
    ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
    LOG(INFO) << "Killing old master to reset the network connection";
    old_master->Shutdown();
  }

  LOG(INFO) << "Waiting for LOCK TABLE to succeed and release it";
  ASSERT_OK(status_future.get());

  LOG(INFO) << "Taking a SHARED lock to ensure that the asynchronous release is infact done.";
  ASSERT_OK(conn2.Execute("BEGIN TRANSACTION;"));
  ASSERT_OK(conn2.Execute("LOCK TABLE test_table IN ACCESS SHARE MODE;"));
  ASSERT_OK(conn2.Execute("COMMIT;"));
  LOG(INFO) << "Acquired and Released shared lock. So the exclusive lock release was processed by "
               "the TServer.";

  LogWaiter log_waiter2(ts2, "Unblocking acquire request.");
  LOG(INFO) << "Allowing blocked acquire request to now proceed.";
  ASSERT_OK(
      cluster_->SetFlag(ts2, "TEST_release_blocked_acquires_to_simulate_out_of_order", "true"));
  ASSERT_OK(log_waiter2.WaitFor(kTimeout));

  auto get_locks_count_on_tserver = [&ts2, this]() -> Result<int64_t> {
    return VERIFY_RESULT(cluster_->GetObjectLockStatus(*ts2)).object_lock_infos_size();
  };

  auto kGracePeriod = MonoDelta::FromMilliseconds(500);
  ASSERT_LE(CoarseMonoClock::Now() + kGracePeriod, lock_request_start + kStatementTimeoutSec * 1s);
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        auto locks_count = VERIFY_RESULT(get_locks_count_on_tserver());
        LOG(INFO) << "Number of locks on test_table: " << locks_count;
        return locks_count > 0;
      },
      kGracePeriod, "Wait for unblocked acquire request to complete"));

  auto expected_cleanup_time = lock_request_start + MonoDelta::FromSeconds(kStatementTimeoutSec) +
                               kPgClientExtraTimeoutMs * 1ms;
  ASSERT_OK(LoggedWait(
      [&]() -> Result<bool> {
        auto locks_count = VERIFY_RESULT(get_locks_count_on_tserver());
        LOG(INFO) << "Number of locks on test_table: " << locks_count;
        return locks_count == 0;
      },
      expected_cleanup_time + kGracePeriod, "Wait for the out-of-order acquire to get cleaned up"));

  LOG(INFO) << "Re-Acquiring an exclusive lock on test table";
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION;"));
  ASSERT_OK(conn.Execute("LOCK TABLE test_table IN ACCESS EXCLUSIVE MODE;"));
  ASSERT_OK(conn.Execute("COMMIT;"));
  LOG(INFO) << "Re-acquire succeeded. Done";
}

INSTANTIATE_TEST_SUITE_P(
    , PgObjecLocksTestOutOfOrderMessageHandling,
    ::testing::Values(
        std::make_tuple(
            DoMasterFailover::kTrue, UseExplicitLocksInsteadOfDdl::kTrue),
        std::make_tuple(
            DoMasterFailover::kFalse, UseExplicitLocksInsteadOfDdl::kTrue),
        std::make_tuple(
            DoMasterFailover::kTrue, UseExplicitLocksInsteadOfDdl::kFalse),
        std::make_tuple(
            DoMasterFailover::kFalse, UseExplicitLocksInsteadOfDdl::kFalse)),
    [](const ::testing::TestParamInfo<
        std::tuple<DoMasterFailover, UseExplicitLocksInsteadOfDdl>>& info) {
      return Format("$0_$1",
          (std::get<0>(info.param) ? "WithMasterFailover" : "NoMasterFailover"),
          (std::get<1>(info.param) ? "UseExplicitLocks" : "UseDdlForLocks"));
    });

// This test relies on the OLM poller to run frequently and timedout waiters, in order to
// check for deadlocks/transaction aborts and retry from pg_client_session if necessary.
TEST_F(PgObjectLocksTestRF1, YB_DISABLE_TEST_IN_TSAN(TestDeadlock)) {
  // Restart the cluster_ with the poll interval set to default.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_olm_poll_interval_ms) = kDefaultLockManagerPollIntervalMs;
  ASSERT_OK(cluster_->RestartSync());
  Init();

  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(0, 10), 0"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test1(k INT)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_refresh_waiter_timeout_ms) = 5000;
  auto conn2 = ASSERT_RESULT(Connect());

  // Deadlock at the tserver's object lock manager
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  ASSERT_OK(conn1.Execute("LOCK TABLE test in ACCESS SHARE mode"));
  ASSERT_OK(conn2.Execute("LOCK TABLE test1 in ACCESS EXCLUSIVE mode"));

  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto s = conn1.Execute("LOCK TABLE test1 in ACCESS SHARE mode");
    EXPECT_OK(conn1.RollbackTransaction());
    return s;
  });

  auto s = conn2.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode");
  ASSERT_OK(conn2.RollbackTransaction());
  if (s.ok()) {
    s = status_future.get();
  } else {
    ASSERT_OK(status_future.get());
  }
  ASSERT_STR_CONTAINS(s.ToString(), "aborted due to a deadlock");

  // Deadlock between row-level locks and object locks.
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  ASSERT_OK(conn1.Execute("UPDATE test SET v=v+1 where k=1"));
  ASSERT_OK(conn2.Execute("LOCK TABLE test1 in ACCESS EXCLUSIVE mode"));

  status_future = std::async(std::launch::async, [&]() -> Status {
    auto s = conn1.Execute("LOCK TABLE test1 in ACCESS SHARE mode");
    SleepFor(FLAGS_transaction_heartbeat_usec * 1us * kTimeMultiplier * 2);
    if (s.ok()) {
      s = conn1.Execute("UPDATE test SET v=v+1 where k=1");
    }
    EXPECT_OK(conn1.RollbackTransaction());
    return s;
  });
  s = conn2.Execute("UPDATE test SET v=v+1 where k=1");
  if (s.ok()) {
    // Give time for the transaction heartheat to realize the abort. That way, conn1's
    // lock request would fail. If not, it will falsely report success, but fail the
    // subsequent statements.
    SleepFor(FLAGS_transaction_heartbeat_usec * 1us * kTimeMultiplier * 2);
    s = conn2.Execute("UPDATE test SET v=v+1 where k=1");
  }
  ASSERT_OK(conn2.RollbackTransaction());
  if (s.ok()) {
    s = status_future.get();
  } else {
    ASSERT_OK(status_future.get());
  }
  ASSERT_STR_CONTAINS(s.ToString(), "aborted due to a deadlock");

  // Deadlock at the master's object lock manager
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  ASSERT_OK(conn1.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode"));
  ASSERT_OK(conn2.Execute("LOCK TABLE test1 in ACCESS EXCLUSIVE mode"));
  status_future = std::async(std::launch::async, [&]() -> Status {
    auto s = conn1.Execute("LOCK TABLE test1 in ACCESS EXCLUSIVE mode");
    EXPECT_OK(conn1.RollbackTransaction());
    return s;
  });
  s = conn2.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode");
  ASSERT_OK(conn2.RollbackTransaction());
  if (s.ok()) {
    s = status_future.get();
  } else {
    ASSERT_OK(status_future.get());
  }
  ASSERT_STR_CONTAINS(s.ToString(), "aborted due to a deadlock");
}

TEST_F(PgObjectLocksTestRF1, TestShutdownWithWaiters) {
  constexpr auto kNumWaiters = 3;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(0, 10), 0"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode"));

  TestThreadHolder thread_holder;
  for (int i = 0 ; i < kNumWaiters; i++) {
    thread_holder.AddThreadFunctor([&]() {
      auto conn = ASSERT_RESULT(Connect());
      ASSERT_OK(conn.ExecuteFormat("SET statement_timeout=$0", 1000 * kTimeMultiplier));
      ASSERT_NOK(conn.Execute("UPDATE test SET v=v+1 WHERE k=1"));
    });
  }
  auto log_waiter = StringWaiterLogSink("has just lost its lease");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_enable_ysql_lease_refresh) = false;
  ASSERT_OK(log_waiter.WaitFor(
      MonoDelta::FromMilliseconds(2 * kDefaultMasterYSQLLeaseTTLMilli * kTimeMultiplier)));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_enable_ysql_lease_refresh) = true;
  thread_holder.JoinAll();
}

TEST_F(PgObjectLocksTestRF1, YB_DISABLE_TEST_IN_TSAN(TestDeadlockFastPath)) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(0, 10), 0"));

  google::SetVLOGLevel("conflict_resolution*", 3);
  {
    RegexWaiterLogSink log_waiter(R"#(.*ResolveTransactionConflicts.*object_locking_txn_meta.*)#");
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn.Execute("UPDATE test SET v=v+1 WHERE k=1"));
    ASSERT_FALSE(log_waiter.IsEventOccurred());
  }

  SyncPoint::GetInstance()->LoadDependency(
      {{"WaitQueue::Impl::SetupWaiterUnlocked:1", "TestDeadlockFastPath"}});
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  RegexWaiterLogSink log_waiter(R"#(.*ResolveOperationConflicts.*object_locking_txn_meta.*)#");
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(Connect());
    return conn.Execute("UPDATE test SET v=v+1 WHERE k=1");
  });
  TEST_SYNC_POINT("TestDeadlockFastPath");
  ASSERT_TRUE(log_waiter.IsEventOccurred());
  auto s = conn.Execute("ALTER TABLE test ADD COLUMN v1 INT");
  if (s.ok()) {
    s = conn.Execute("UPDATE test SET v=v+1 WHERE k=1");
  }
  if (s.ok()) {
    ASSERT_NOK(status_future.get());
    ASSERT_OK(conn.CommitTransaction());
  } else {
    ASSERT_OK(status_future.get());
    ASSERT_OK(conn.RollbackTransaction());
  }
}

TEST_F(PgObjectLocksTestRF1, TestDisableReuseAbortedPlainTxn) {
  constexpr auto kStatementTimeoutMs = 1000 * kTimeMultiplier;
  // Restart the cluster_ with the poll interval set to 5x of statment timeout
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_olm_poll_interval_ms) = 5 * kStatementTimeoutMs;
  google::SetVLOGLevel("pg_client_session*", 1);
  ASSERT_OK(cluster_->RestartSync());
  Init();

  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  ASSERT_OK(conn1.Execute("CREATE TABLE test1(k INT)"));

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode"));

  auto conn2 = ASSERT_RESULT(Connect());
  // TODO(#26792): Change to LOCK_TIMEOUT once GH is addressed.
  ASSERT_OK(conn2.ExecuteFormat("SET statement_timeout=$0", kStatementTimeoutMs));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  auto log_waiter = StringWaiterLogSink("Consuming re-usable kPlain txn");
  ASSERT_OK(conn2.Execute("LOCK TABLE test1 in ACCESS SHARE mode"));
  // Would timeout before the waiting lock at the OLM is released.
  ASSERT_NOK(conn2.Execute("LOCK TABLE test in ACCESS SHARE mode"));
  ASSERT_OK(conn2.RollbackTransaction());
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(2 * kTimeMultiplier)));
  ASSERT_OK(conn1.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn2.FetchRow<PGUint64>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(AssertNumLocks(0, 0));
}

#ifndef NDEBUG
TEST_F(PgObjectLocksTestRF1, TestDisableReuseOfFailedTxn) {
  google::SetVLOGLevel("pg_client_session*", 1);
  google::SetVLOGLevel("transaction*", 1);
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));

  TransactionId txn_id = TransactionId::Nil();
  yb::SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::Impl::DoAcquireObjectLock",
      [&](void* arg) { txn_id = *(static_cast<TransactionId*>(arg)); });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn1.Execute("LOCK TABLE test in ACCESS SHARE mode"));
  ASSERT_TRUE(!txn_id.Nil());
  SyncPoint::GetInstance()->DisableProcessing();

  auto conn2 = ASSERT_RESULT(Connect());
  auto log_waiter1 = RegexWaiterLogSink(Format(".*$0.*Heartbeat failed.*", txn_id));
  auto log_waiter2 = StringWaiterLogSink("Clearing lock owner registration for remote aborted txn");
  ASSERT_TRUE(ASSERT_RESULT(
      conn2.FetchRow<bool>(Format("SELECT yb_cancel_transaction('$0')", txn_id))));
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
  ASSERT_OK(conn1.Execute("COMMIT"));

  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(2 * kTimeMultiplier)));
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_OK(AssertNumLocks(0, 0));
}

TEST_F(PgObjectLocksTestRF1, TestDisableReuseOfFailedTxnImplicit) {
  google::SetVLOGLevel("pg_client_session*", 1);
  google::SetVLOGLevel("transaction*", 1);
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));
  }

  TransactionId txn_id = TransactionId::Nil();
  yb::SyncPoint::GetInstance()->SetCallBack(
      "TransactionProvider::NextTxnMetaForPlain",
      [&](void* arg) { txn_id = *(static_cast<TransactionId*>(arg)); });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Fetch("SELECT * FROM test"));
  ASSERT_TRUE(!txn_id.Nil());
  SyncPoint::GetInstance()->DisableProcessing();

  auto conn2 = ASSERT_RESULT(Connect());
  auto log_waiter1 = RegexWaiterLogSink(Format(".*$0.*Heartbeat failed.*", txn_id));
  auto log_waiter2 = StringWaiterLogSink("Clearing lock owner registration for remote aborted txn");
  ASSERT_TRUE(ASSERT_RESULT(
      conn2.FetchRow<bool>(Format("SELECT yb_cancel_transaction('$0')", txn_id))));
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(2 * kTimeMultiplier)));

  TransactionId old_txn_id = txn_id;
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  auto log_waiter3 = StringWaiterLogSink("Consuming re-usable kPlain txn");
  // TODO(#33274): This query will fail, because we try to use the aborted transaction, and do not
  // transparently retry.
  (void) conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test");
  ASSERT_OK(log_waiter3.WaitFor(-10s));
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM test")), 10);
  ASSERT_NE(old_txn_id, txn_id);
  ASSERT_OK(AssertNumLocks(0, 0));
}
#endif

TEST_F(PgObjectLocksTestRF1, TestDisableReuseOfBlockerTxn) {
  google::SetVLOGLevel("object_lock_manager*", 1);
  google::SetVLOGLevel("pg_client_session*", 1);
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test SELECT generate_series(1, 10), 0"));

  ASSERT_OK(conn1.Execute("BEGIN"));
  ASSERT_OK(conn1.Fetch("SELECT * FROM test"));

  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.Execute("BEGIN"));
  auto log_waiter1 = StringWaiterLogSink("added to wait-queue on");
  auto status_future1 = std::async(std::launch::async, [&] -> Status {
    return conn2.Execute("ALTER TABLE test ADD COLUMN v1 INT DEFAULT 0");
  });
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));

  auto log_waiter2 = StringWaiterLogSink("Consuming re-usable kPlain txn");
  ASSERT_OK(conn1.Execute("COMMIT"));
  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
  ASSERT_OK(status_future1.get());

  auto log_waiter3 = StringWaiterLogSink("added to wait-queue on");
  auto status_future2 = std::async(std::launch::async, [&] -> Status {
    return ResultToStatus(conn1.Fetch("SELECT * FROM test"));
  });
  ASSERT_OK(log_waiter3.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));
  SleepFor(2s * kTimeMultiplier);

  ASSERT_OK(conn2.Execute("COMMIT"));
  ASSERT_OK(status_future2.get());
  ASSERT_OK(AssertNumLocks(0, 0));
}

TEST_F(PgObjectLocksTestRF1, TestRedundantLockIsServedLocallyInYsql) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_olm_serve_redundant_lock) = true;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE pk(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO pk SELECT generate_series(1, 1000), 0"));

  // Assert redundant table_open on pk is skipped.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO pk VALUES(2000, 0)"));
  auto num_initial_locks = NumGrantedLocks();
  ASSERT_OK(conn.Execute("INSERT INTO pk VALUES(3000, 0)"));
  ASSERT_EQ(num_initial_locks, NumGrantedLocks());
  ASSERT_OK(conn.Execute("COMMIT"));
}

// Forces a full relcache preload on every new connection.
class PgObjectLocksTestRF1FullPreload : public PgObjectLocksTestRF1 {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_preload_additional_tables) = true;
    PgObjectLocksTestRF1::SetUp();
  }
};

// The relcache preload reads catalogs at a versioned catalog snapshot and must not take object
// locks on them, so a new connection must not wait on a conflicting catalog lock. Catalog reads
// outside the preload still lock.
TEST_F(PgObjectLocksTestRF1FullPreload, RelcachePreloadDoesNotTakeCatalogObjectLocks) {
  // pg_index is read under AccessShareLock by YBUpdateRelationsIndicies during the preload.
  auto lock_holder = ASSERT_RESULT(Connect());
  ASSERT_OK(lock_holder.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(lock_holder.Execute("LOCK TABLE pg_index IN ACCESS EXCLUSIVE MODE"));

  auto connect_future = std::async(std::launch::async, [this] { return Connect(); });
  const auto connect_status = connect_future.wait_for(std::chrono::seconds(30 * kTimeMultiplier));
  if (connect_status != std::future_status::ready) {
    // Unblock the connection so the future's destructor does not wait out the RPC timeout.
    ASSERT_OK(lock_holder.CommitTransaction());
  }
  ASSERT_EQ(connect_status, std::future_status::ready)
      << "New connection blocked on the catalog lock held by another session";
  auto conn = ASSERT_RESULT(connect_future.get());
  ASSERT_OK(conn.Fetch("SELECT 1"));

  // A catalog read outside the preload still takes its lock and waits on the holder.
  ASSERT_OK(conn.Execute("SET lock_timeout = '2s'"));
  auto status = conn.Fetch("SELECT count(*) FROM pg_index");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.status().ToString(), "canceling statement due to lock timeout");

  ASSERT_OK(lock_holder.CommitTransaction());
  ASSERT_OK(conn.Fetch("SELECT count(*) FROM pg_index"));
}

class PgObjectLocksBothPathsTest : public PgObjectLocksTestRF1,
                                   public ::testing::WithParamInterface<bool> {
 protected:
  void BeforePgProcessStart() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = GetParam();
  }

  Status WaitForLockManagerStatusTablet(
      TransactionId txn_id, const TabletId& expected_tablet) {
    return WaitFor([&] {
      auto olm_status_tablet = ts_lock_manager_->TEST_GetStatusTabletForTxn(txn_id);
      if (olm_status_tablet == expected_tablet) {
        return true;
      }
      LOG(INFO) << "Transaction status tablet changed to " << expected_tablet << " but "
                << "ObjectLockManager has " << olm_status_tablet;
      return false;
    }, 5s * kTimeMultiplier, "Waiting for status tablet to change");
  }
};

TEST_P(PgObjectLocksBothPathsTest, TestLocalLockTransactionPromotion) {
  auto conn = ASSERT_RESULT(Connect());

  // Tablespace-based placement allows for testing promotion in a RF1 setup.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_tablespace_based_transaction_placement) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_consider_all_local_transaction_tables_local) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_track_last_transaction) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_tablespace_info_refresh_secs) = 1;

  auto log_waiter = RegexWaiterLogSink(Format(
      ".*Received status tablets \\(version bump from .+ to $0\\).*",
      2 * (1 + FLAGS_transaction_table_num_tablets)));
  ASSERT_OK(conn.Execute(
      R"#(CREATE TABLESPACE ts WITH (replica_placement = '{
        "num_replicas": 1,
        "placement_blocks": [{
          "cloud": "cloud1",
          "region": "region1",
          "zone": "zone",
          "min_num_replicas": 1
        }]
      }'))#"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_local1(x int) TABLESPACE ts"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_local2(x int) TABLESPACE ts"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_global(x int)"));
  ASSERT_OK(log_waiter.WaitFor(5s * kTimeMultiplier));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test_local1 VALUES(0)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_local2 VALUES(0)"));
  ASSERT_OK(conn.RollbackTransaction());

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test_local1 VALUES(0)"));

  auto txn =
      cluster_->mini_tablet_server(0)->server()->TransactionPool().TEST_GetLastTransaction();
  auto initial_metadata = ASSERT_RESULT(txn->metadata());
  auto txn_id = initial_metadata.transaction_id;
  auto old_status_tablet = initial_metadata.status_tablet;
  ASSERT_OK(conn.Execute("INSERT INTO test_global VALUES(0)"));

  auto final_metadata = ASSERT_RESULT(txn->metadata());
  auto new_status_tablet = final_metadata.status_tablet;
  ASSERT_NE(old_status_tablet, new_status_tablet);

  if (!FLAGS_enable_object_lock_fastpath) {
    ASSERT_OK(WaitForLockManagerStatusTablet(txn_id, new_status_tablet));
  }

  ASSERT_OK(conn.Execute("INSERT INTO test_local2 VALUES(0)"));
  if (FLAGS_enable_object_lock_fastpath) {
    ts_lock_manager_->TEST_ConsumePendingSharedLockRequests();
  }
  ASSERT_OK(WaitForLockManagerStatusTablet(txn_id, new_status_tablet));
  ASSERT_OK(conn.CommitTransaction());
}

INSTANTIATE_TEST_CASE_P(
    Fastpath, PgObjectLocksBothPathsTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
      return info.param ? "Fastpath" : "RPC";
    });

class PgObjectLocksFastpathTest : public PgObjectLocksTestRF1 {
 protected:
  auto TServerSharedObject() {
    return cluster_->mini_tablet_server(0)->server()->shared_object();
  }

  docdb::ObjectLockSharedStateManager& ObjectLockSharedStateManager() {
    return *cluster_->mini_tablet_server(0)->server()->ObjectLockSharedStateManager();
  }

  void BeforePgProcessStart() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = true;
  }

  void SetUp() override {
    PgObjectLocksTestRF1::SetUp();
    auto& shared_object = *TServerSharedObject().get();
    ASSERT_OK(shared_object.WaitAllocatorsInitialized());

    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE test(k INT)"));
  }

  template<typename Metric>
  auto ExpectMetricIncrease(const auto& prototype, auto delta) {
    auto& metric_entity = cluster_->mini_tablet_server(0)->metric_entity();
    auto metric = metric_entity.FindOrNull<Metric>(prototype);
    auto initial = metric->value();
    return ScopeExit([initial, delta, metric = std::move(metric)] {
      auto value = metric->value();
      EXPECT_EQ(value - initial, delta)
          << "Expected delta of " << delta << ", actual: " << (value - initial)
          << ", change from " << initial << " to " << value;
    });
  }
};

TEST_F(PgObjectLocksFastpathTest, TestReadOnlyTransaction) {
  auto conn = ASSERT_RESULT(Connect());

  // Get catalog reads out of the way since they acquire a bunch of unrelated locks.
  ASSERT_OK(conn.Fetch("SELECT * FROM test"));

  // Test postgres "read-only" transactions (including single-shard writes) acquire and release
  // entirely on postgres side.

  // Read statement.
  {
    auto g1 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/1);
    auto g2 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_releases, /*delta=*/1);
    ASSERT_OK(conn.Fetch("SELECT * FROM test"));
  }

  // Single-shard write.
  {
    auto g1 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/2);
    auto g2 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_releases, /*delta=*/1);
    ASSERT_OK(conn.Execute("INSERT INTO test VALUES(1)"));
  }

  // Transaction that only reads.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/1);
    ASSERT_OK(conn.Fetch("SELECT * FROM test"));
  }
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_releases, /*delta=*/1);
    ASSERT_OK(conn.CommitTransaction());
  }
}

// GH #35007, #36262: a statement that is transparently retried must still hold its table locks
// afterwards, so a conflicting DDL waits for it. Applying a txn restart on the tserver releases all
// of the session's fastpath locks, so it must happen before the retry re-acquires them.
class PgObjectLocksRetryTest : public PgObjectLocksTestRF1,
                               public ::testing::WithParamInterface<bool> {
 protected:
  struct RetryCase {
    IsolationLevel isolation;
    bool in_txn_block;
    bool after_first_statement = false;

    std::string ToString() const {
      return Format(
          "{ isolation: $0 in_txn_block: $1 after_first_statement: $2 }",
          IsolationLevel_Name(isolation), in_txn_block, after_first_statement);
    }
  };

  void BeforePgProcessStart() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = true;
    // PgMiniTestBase turns online index backfill off; production has it on.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_disable_index_backfill) = false;
  }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    PgObjectLocksTestRF1::SetUp();
    if (GetParam()) {
      auto& shared_object = *cluster_->mini_tablet_server(0)->server()->shared_object().get();
      ASSERT_OK(shared_object.WaitAllocatorsInitialized());
    }
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE hot (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO hot VALUES (1, 0)"));
    ASSERT_OK(conn.Execute("CREATE TABLE t2 (id INT PRIMARY KEY, v INT)"));
    // A fan-out read runs at a read time picked by the client, so an injected restart reaches
    // postgres instead of being retried inside DocDB.
    ASSERT_OK(conn.Execute("CREATE TABLE gate (k INT, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS"));
    ASSERT_OK(conn.Execute("INSERT INTO gate SELECT generate_series(1, 10)"));
  }

  void DoTearDown() override {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
    SyncPoint::GetInstance()->ClearTrace();
    PgObjectLocksTestRF1::DoTearDown();
  }

  Result<PGConn> ConnectWriter(bool simple_query_protocol = false) {
    auto conn = VERIFY_RESULT(PGConnBuilder(MakeConnSettings()).Connect(simple_query_protocol));
    RETURN_NOT_OK(SetupConnection(&conn));
    // QPM explains a newly seen plan at ExecutorEnd, which re-opens its tables with ACCESS SHARE
    // after the retry and would block the DDL on its own, hiding a lost ROW EXCLUSIVE lock.
    RETURN_NOT_OK(conn.Execute("SET yb_pg_stat_plans_track = 'none'"));
    return conn;
  }

  static constexpr auto kT2Ddl = "ALTER TABLE t2 ADD CONSTRAINT t2_nonneg CHECK (v >= 0) NOT VALID";

  void AssertDdlWaitsForWriter(const std::string& ddl = kT2Ddl) {
    auto ddl_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(ddl_conn.Execute("SET statement_timeout = '3s'"));
    ASSERT_NOK_STR_CONTAINS(ddl_conn.Execute(ddl), "statement timeout");
  }

  static Status WaitForWaitEvent(PGConn& conn, int writer_pid, const std::string& wait_event) {
    return WaitFor(
        [&conn, writer_pid, &wait_event]() -> Result<bool> {
          return VERIFY_RESULT(conn.FetchRow<PGUint64>(Format(
              "SELECT COUNT(*) FROM pg_stat_activity WHERE pid = $0 AND wait_event = '$1'",
              writer_pid, wait_event))) == 1;
        },
        30s * kTimeMultiplier, Format("writer waiting on $0", wait_event));
  }

  // Runs stmt_format on the writer as retry_case dictates and asserts that ddl still waits for the
  // writer afterwards. stmt_format's $0 is a filter that, outside a txn block, makes the
  // statement sleep at its end, so the lock is checked while the statement still holds it.
  // before_statement runs just before the statement, while_running while it runs.
  void RunRetriedStatement(
      PGConn& writer, const RetryCase& retry_case, const std::string& stmt_format,
      const std::function<void()>& before_statement,
      const std::function<void(PGConn&, int)>& while_running,
      const std::string& ddl = kT2Ddl) {
    SCOPED_TRACE(retry_case.ToString());
    LOG(INFO) << "Case: " << retry_case.ToString();
    auto conn = ASSERT_RESULT(Connect());
    const auto writer_pid = ASSERT_RESULT(writer.FetchRow<int32_t>("SELECT pg_backend_pid()"));
    if (retry_case.in_txn_block) {
      ASSERT_OK(writer.StartTransaction(retry_case.isolation));
      if (retry_case.after_first_statement) {
        ASSERT_OK(writer.Fetch("SELECT * FROM hot"));
      }
    } else {
      ASSERT_OK(writer.ExecuteFormat(
          "SET default_transaction_isolation = '$0'", PgIsolationName(retry_case.isolation)));
    }
    before_statement();
    TestThreadHolder thread_holder;
    const auto stmt =
        Format(stmt_format, retry_case.in_txn_block ? "true" : "pg_sleep(10) IS NOT NULL");
    thread_holder.AddThreadFunctor([&writer, &stmt] {
      if (stmt.starts_with("SELECT")) {
        ASSERT_OK(writer.Fetch(stmt));
      } else {
        ASSERT_OK(writer.Execute(stmt));
      }
    });
    while_running(conn, writer_pid);
    if (!retry_case.in_txn_block) {
      ASSERT_OK(WaitForWaitEvent(conn, writer_pid, "PgSleep"));
      AssertDdlWaitsForWriter(ddl);
    }
    thread_holder.JoinAll();
    if (retry_case.in_txn_block) {
      AssertDdlWaitsForWriter(ddl);
      ASSERT_OK(writer.CommitTransaction());
    }
    ASSERT_OK(writer.Execute("DELETE FROM t2"));
  }

  static std::string_view PgIsolationName(IsolationLevel isolation) {
    switch (isolation) {
      case IsolationLevel::READ_COMMITTED: return "read committed";
      case IsolationLevel::SNAPSHOT_ISOLATION: return "repeatable read";
      case IsolationLevel::SERIALIZABLE_ISOLATION: return "serializable";
      default: break;
    }
    LOG(FATAL) << "Unexpected isolation level " << isolation;
    return {};
  }
};

TEST_P(PgObjectLocksRetryTest, TableLocksSurviveReadRestartRetry) {
  auto writer = ASSERT_RESULT(ConnectWriter());
  std::atomic<int> restarts{0};
  SyncPoint::GetInstance()->SetCallBack("PgClientSession::RestartTransactionForRetry", [&](void*) {
    ++restarts;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
  });
  SyncPoint::GetInstance()->EnableProcessing();
  const auto inject_restart = [] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 1.0;
  };
  const auto wait_for_restart = [&restarts](PGConn&, int) {
    ASSERT_OK(WaitFor(
        [&restarts] { return restarts.load() >= 1; }, 30s * kTimeMultiplier,
        "read restart retry"));
  };

  for (const auto& retry_case : {
           RetryCase{IsolationLevel::SNAPSHOT_ISOLATION, /* in_txn_block= */ true},
           RetryCase{IsolationLevel::SNAPSHOT_ISOLATION, /* in_txn_block= */ false},
           RetryCase{IsolationLevel::READ_COMMITTED, /* in_txn_block= */ true},
           RetryCase{IsolationLevel::READ_COMMITTED, /* in_txn_block= */ true,
                     /* after_first_statement= */ true},
           RetryCase{IsolationLevel::READ_COMMITTED, /* in_txn_block= */ false}}) {
    restarts = 0;
    RunRetriedStatement(
        writer, retry_case,
        /* stmt_format= */
        "INSERT INTO t2 SELECT 1, n FROM (SELECT COUNT(*) AS n FROM gate) c WHERE $0",
        /* before_statement= */ inject_restart, /* while_running= */ wait_for_restart);
  }

  // A read-only autocommit statement runs without a distributed transaction.
  for (const auto isolation :
       {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::READ_COMMITTED}) {
    restarts = 0;
    RunRetriedStatement(
        writer, RetryCase{isolation, /* in_txn_block= */ false},
        /* stmt_format= */ "SELECT n FROM (SELECT COUNT(*) AS n FROM gate) c WHERE $0",
        /* before_statement= */ inject_restart, /* while_running= */ wait_for_restart,
        /* ddl= */ "ALTER TABLE gate ADD COLUMN extra INT");
  }
}

TEST_P(PgObjectLocksRetryTest, ReadRestartRetryConvergesWithInjectionOn) {
  auto writer = ASSERT_RESULT(ConnectWriter());
  // An injected restart lands no later than the current time, so every retry is restarted again
  // until the clock passes the capped global limit, up to max_clock_skew after the first attempt.
  // How many retries that takes depends on how fast each one is, so bound the statement by time
  // instead: a retry whose window is not capped never converges and hits the timeout.
  ASSERT_OK(writer.Execute("SET yb_max_query_layer_retries = 1000000"));
  ASSERT_OK(writer.ExecuteFormat("SET statement_timeout = '$0s'", 30 * kTimeMultiplier));

  std::atomic<int> restarts{0};
  SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::RestartTransactionForRetry", [&](void*) { ++restarts; });
  SyncPoint::GetInstance()->EnableProcessing();

  for (const auto isolation :
       {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::READ_COMMITTED}) {
    SCOPED_TRACE(IsolationLevel_Name(isolation));
    restarts = 0;
    ASSERT_OK(writer.StartTransaction(isolation));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 1.0;
    auto status = writer.Execute("INSERT INTO t2 SELECT 1, COUNT(*) FROM gate");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
    ASSERT_OK(status);
    ASSERT_OK(writer.CommitTransaction());
    LOG(INFO) << IsolationLevel_Name(isolation) << " restarts: " << restarts.load();
    ASSERT_GE(restarts.load(), 1);
    ASSERT_OK(writer.Execute("DELETE FROM t2"));
  }
}

// A tablet restarts a statement at most once. The retry reads that tablet with the local limit
// the failed attempt learned, so a write that commits while the retry runs is not in doubt.
TEST_P(PgObjectLocksRetryTest, ReadRestartRetryKeepsLocalLimits) {
  constexpr auto kNumTablets = 3;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE lim (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO $0 TABLETS", kNumTablets));
  ASSERT_OK(conn.Execute("INSERT INTO lim SELECT s, 0 FROM generate_series(1, 30) AS s"));
  auto writer = ASSERT_RESULT(ConnectWriter());
  ASSERT_OK(writer.Execute("SET yb_max_query_layer_retries = 1000"));

  std::atomic<int> restarts{0};
  SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::RestartTransactionForRetry", [&](void*) { ++restarts; });
  // Each tablet's read of the statement first commits a write to every tablet of lim. The write
  // lands after the statement's read time was picked and before this tablet is read.
  std::mutex mutex;
  std::atomic<bool> write_before_read{false};
  SyncPoint::GetInstance()->SetCallBack(
      "Tablet::DoHandlePgsqlReadRequest::Aggregate", [&](void*) {
        if (!write_before_read) {
          return;
        }
        std::lock_guard lock(mutex);
        ASSERT_OK(conn.Execute("UPDATE lim SET v = v + 1"));
      });
  SyncPoint::GetInstance()->EnableProcessing();

  ASSERT_OK(writer.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  write_before_read = true;
  auto count = writer.FetchRow<PGUint64>("SELECT COUNT(*) FROM lim");
  write_before_read = false;
  ASSERT_OK(count);
  LOG(INFO) << "restarts: " << restarts.load();
  ASSERT_LE(restarts.load(), kNumTablets);
  ASSERT_OK(writer.CommitTransaction());
}

// A read in a transaction that starts after the retried statement commits has an uncertainty
// window, like any other read. An injected restart fires only on a read that has one.
TEST_P(PgObjectLocksRetryTest, ReadRestartRetryLimitsEndWithTheTransaction) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE leak (k INT, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO leak SELECT generate_series(1, 30)"));
  // The first read is restarted, so the CALL is retried.
  ASSERT_OK(conn.Execute(
      "CREATE PROCEDURE p_retried() LANGUAGE plpgsql AS $$ DECLARE n INT; BEGIN "
      "SELECT COUNT(*) INTO n FROM leak; COMMIT; "
      "SELECT COUNT(*) INTO n FROM leak; END $$"));
  // The same post-commit read, with no retry before it.
  ASSERT_OK(conn.Execute(
      "CREATE PROCEDURE p_control() LANGUAGE plpgsql AS $$ DECLARE n INT; BEGIN "
      "COMMIT; SELECT COUNT(*) INTO n FROM leak; END $$"));

  auto writer = ASSERT_RESULT(ConnectWriter());
  // p_retried's first read converges only once the clock passes the capped global limit, so bound
  // it by time rather than by a retry count that depends on how fast each retry is.
  ASSERT_OK(writer.Execute("SET yb_max_query_layer_retries = 1000000"));
  ASSERT_OK(writer.ExecuteFormat("SET statement_timeout = '$0s'", 30 * kTimeMultiplier));
  ASSERT_OK(writer.Execute("SET default_transaction_isolation = 'read committed'"));

  std::atomic<int> retries{0};
  SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::RestartTransactionForRetry", [&](void*) { ++retries; });
  SyncPoint::GetInstance()->EnableProcessing();

  auto call_with_injection = [&](const std::string& proc) {
    retries = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 1.0;
    auto status = writer.ExecuteFormat("CALL $0()", proc);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
    LOG(INFO) << proc << ": " << status << ", retries: " << retries.load();
    return status;
  };

  // The post-commit read is restarted, and a restart after a COMMIT is not retried.
  for (const auto& proc : {"p_control", "p_retried"}) {
    const auto status = call_with_injection(proc);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "Restart read required");
    ASSERT_STR_NOT_CONTAINS(status.ToString(), "exhausted");
  }
}

// Two writers, one per query protocol, keep updating the same rows, each statement at a random
// isolation level and in autocommit or a txn block at random, while another session creates, checks
// and drops an index on the table. The writers' statements are retried after injected read
// restarts and wait queue conflicts, and every index must stay consistent with the retried writes.
TEST_P(PgObjectLocksRetryTest, IndexStaysConsistentUnderRetriedWrites) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE stress (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO stress SELECT generate_series(1, 30), 0"));

  std::atomic<int> retries{0};
  SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::RestartTransactionForRetry", [&retries](void*) { ++retries; });
  SyncPoint::GetInstance()->EnableProcessing();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0.02;

  constexpr std::array kIsolations = {"repeatable read", "read committed", "serializable"};
  std::array<std::atomic<int>, kIsolations.size()> writes{};
  std::array<std::atomic<int>, kIsolations.size()> aborts{};
  TestThreadHolder thread_holder;
  for (const auto simple_query_protocol : {true, false}) {
    thread_holder.AddThreadFunctor(
        [this, simple_query_protocol, &kIsolations, &writes, &aborts,
         &stop = thread_holder.stop_flag()] {
      auto writer = ASSERT_RESULT(ConnectWriter(simple_query_protocol));
      while (!stop.load()) {
        const auto i = RandomUniformInt<size_t>(0, kIsolations.size() - 1);
        const auto in_txn_block = RandomUniformBool();
        if (in_txn_block) {
          ASSERT_OK(writer.ExecuteFormat("BEGIN ISOLATION LEVEL $0", kIsolations[i]));
        } else {
          ASSERT_OK(writer.ExecuteFormat(
              "SET default_transaction_isolation = '$0'", kIsolations[i]));
        }
        // Scans every tablet, so the read time is picked by the client and an injected read
        // restart reaches the query layer.
        auto status = writer.Execute("UPDATE stress SET v = v + 1 WHERE k % 3 = 0");
        if (status.ok() && in_txn_block) {
          status = writer.Execute("COMMIT");
        }
        if (status.ok()) {
          ++writes[i];
          continue;
        }
        // Serialization failures (including schema version mismatches from the online index
        // build) and deadlocks are left to the client, e.g. when they hit a statement that can't
        // be retried.
        const auto message = status.ToString();
        ASSERT_TRUE(message.find("pgsql error 40001") != std::string::npos ||
                    message.find("pgsql error 40P01") != std::string::npos) << message;
        ++aborts[i];
        if (in_txn_block) {
          ASSERT_OK(writer.Execute("ROLLBACK"));
        }
      }
    });
  }

  for (int i = 0; i < 20; ++i) {
    ASSERT_OK(conn.Execute("CREATE INDEX stress_v ON stress (v)"));
    ASSERT_OK(conn.Fetch("SELECT yb_index_check('stress_v'::regclass)"));
    ASSERT_OK(conn.Execute("DROP INDEX stress_v"));
  }
  thread_holder.Stop();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
  for (size_t i = 0; i < kIsolations.size(); ++i) {
    LOG(INFO) << kIsolations[i] << " writes: " << writes[i].load()
              << ", aborts: " << aborts[i].load();
  }
  LOG(INFO) << "retries: " << retries.load();
  ASSERT_GE(retries.load(), 1);
}

// After a read restart, the probe function reads only retry_reads: it reads the 3-tablet gate
// table on its first call only, counted with a sequence, which retries don't roll back. An injected
// restart fires only on a read that has an uncertainty window, so the retry must succeed on its
// first attempt when retry_reads has none.
class PgObjectLocksRetryReadTimeTest : public PgObjectLocksRetryTest {
 protected:
  void CreateProbe(PGConn& conn, int id, const std::string& retry_reads) {
    ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE attempt_seq_$0", id));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE FUNCTION probe_$0() RETURNS BIGINT LANGUAGE plpgsql AS $$$$ "
        "DECLARE n BIGINT := 0; BEGIN "
        "IF nextval('attempt_seq_$0') = 1 THEN SELECT COUNT(*) INTO n FROM gate; "
        "ELSE $1 END IF; RETURN n; END $$$$",
        id, retry_reads));
  }

  Status RunWithInjection(PGConn& writer, const std::string& stmt, int* retries) {
    std::atomic<int> count{0};
    SyncPoint::GetInstance()->SetCallBack(
        "PgClientSession::RestartTransactionForRetry", [&count](void*) { ++count; });
    SyncPoint::GetInstance()->EnableProcessing();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 1.0;
    auto status =
        stmt.starts_with("SELECT") ? ResultToStatus(writer.Fetch(stmt)) : writer.Execute(stmt);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
    *retries = count.load();
    LOG(INFO) << stmt << ": " << status << ", retries: " << *retries;
    return status;
  }
};

// A catalog read keeps its clamped read time, with no uncertainty window, in a read restart retry.
TEST_P(PgObjectLocksRetryReadTimeTest, ClampedCatalogReadInRetry) {
  auto conn = ASSERT_RESULT(Connect());
  auto writer = ASSERT_RESULT(ConnectWriter());
  int id = 0;
  for (const auto isolation :
       {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::READ_COMMITTED}) {
    SCOPED_TRACE(IsolationLevel_Name(isolation));
    CreateProbe(conn, ++id, "SELECT COUNT(*) INTO n FROM pg_class WHERE relname = 'gate';");
    ASSERT_OK(writer.StartTransaction(isolation));
    int retries = 0;
    ASSERT_OK(RunWithInjection(writer, Format("SELECT probe_$0()", id), &retries));
    ASSERT_EQ(retries, 1);
    ASSERT_OK(writer.CommitTransaction());
  }
}

// A non-transactional write gets its read time from the storage layer in a read restart retry.
TEST_P(PgObjectLocksRetryReadTimeTest, NonTransactionalWriteInRetry) {
  auto conn = ASSERT_RESULT(Connect());
  auto writer = ASSERT_RESULT(ConnectWriter());
  ASSERT_OK(writer.Execute("SET yb_disable_transactional_writes = true"));
  int id = 0;
  for (const auto isolation :
       {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::READ_COMMITTED}) {
    SCOPED_TRACE(IsolationLevel_Name(isolation));
    CreateProbe(conn, ++id, "NULL;");
    ASSERT_OK(writer.ExecuteFormat(
        "SET default_transaction_isolation = '$0'", PgIsolationName(isolation)));
    int retries = 0;
    ASSERT_OK(RunWithInjection(
        writer, Format("INSERT INTO t2 SELECT $0, probe_$0()", id), &retries));
    ASSERT_EQ(retries, 1);
  }
}

INSTANTIATE_TEST_CASE_P(
    Fastpath, PgObjectLocksRetryReadTimeTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
      return info.param ? "Fastpath" : "RPC";
    });

INSTANTIATE_TEST_CASE_P(
    Fastpath, PgObjectLocksRetryTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
      return info.param ? "Fastpath" : "RPC";
    });

TEST_F(PgObjectLocksFastpathTest, TestTServerSharedMemAcquire) {
  auto conn = ASSERT_RESULT(Connect());

  // Consume the plain transaction.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES(1)"));
  ASSERT_OK(conn.CommitTransaction());

  // This needs to go to TServer for a new transaction, but otherwise can use shared memory. It
  // should not prevent postgres-side release.
  {
    auto g1 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_tserver_acquires, /*delta=*/2);
    auto g2 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_releases, /*delta=*/1);
    ASSERT_OK(conn.Execute("INSERT INTO test VALUES(1)"));
  }
}

TEST_F(PgObjectLocksFastpathTest, TestTServerSharedMemRelease) {
  auto conn = ASSERT_RESULT(Connect());

  // Get catalog reads out of the way since they acquire a bunch of unrelated locks.
  ASSERT_OK(conn.Fetch("SELECT * FROM test"));

  // Test case where we release as part of FinishTransaction, but do not need to involve
  // ObjectLockManager since all locks are in shared memory.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/2);
    ASSERT_OK(conn.Execute("INSERT INTO test VALUES(1)"));
  }
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_tserver_releases, /*delta=*/1);
    ASSERT_OK(conn.CommitTransaction());
  }
}

TEST_F(PgObjectLocksFastpathTest, TestTServerLockManagerRelease) {
  auto conn1 = ASSERT_RESULT(Connect());

  // Get catalog reads out of the way since they acquire a bunch of unrelated locks.
  ASSERT_OK(conn1.Fetch("SELECT * FROM test"));

  // Block conn1 from taking anything greater than ACCESS SHARE.
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.Execute("LOCK TABLE test IN EXCLUSIVE MODE"));

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // ACCESS SHARE can use fastpath.
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/1);
    ASSERT_OK(conn1.Execute("LOCK TABLE test IN ACCESS SHARE MODE"));
  }

  // ROW SHARE should go to ObjectLockManager (and block until conn2 commits).
  {
    std::jthread t([&] {
      std::this_thread::sleep_for(2s);
      ASSERT_OK(conn2.CommitTransaction());
    });
    auto g = ExpectMetricIncrease<Counter>(METRIC_object_locking_lock_acquires, /*delta=*/1);
    ASSERT_OK(conn1.Execute("LOCK TABLE test IN ROW SHARE MODE"));
  }

  // ROW EXCLUSIVE can use fastpath since conn2 has committed.
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/2);
    ASSERT_OK(conn1.Execute("LOCK TABLE test IN ROW EXCLUSIVE MODE"));
  }

  // We must release via ObjectLockManager so that the transaction entry is cleaned up properly.
  {
    auto g = ExpectMetricIncrease<Counter>(METRIC_object_locking_lock_releases, /*delta=*/1);
    ASSERT_OK(conn1.CommitTransaction());
  }
}

// pg_relation_size opens the relation with AccessShareLock and releases it when done, so postgres
// re-requests the lock on every call. A lock already held by the transaction should not be
// requested again, until the transaction ends or the subtransaction holding it is rolled back.
TEST_F(PgObjectLocksFastpathTest, TestRepeatedLockRequestSkipped) {
  constexpr auto kRelationSizeQuery = "SELECT pg_relation_size('test'::regclass)";
  auto conn = ASSERT_RESULT(Connect());
  // Get catalog reads out of the way since they acquire a bunch of unrelated locks.
  ASSERT_OK(conn.Fetch(kRelationSizeQuery));

  auto expect_fastpath_acquires = [this](uint64_t delta) {
    return ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, delta);
  };

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  {
    auto g = expect_fastpath_acquires(1);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }
  {
    auto g1 = expect_fastpath_acquires(0);
    auto g2 = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_tserver_acquires, /*delta=*/0);
    auto g3 = ExpectMetricIncrease<Counter>(METRIC_object_locking_lock_acquires, /*delta=*/0);
    for (int i = 0; i < 3; ++i) {
      ASSERT_OK(conn.Fetch(kRelationSizeQuery));
    }
  }
  ASSERT_OK(conn.CommitTransaction());

  // A new transaction acquires the lock again. A lock acquired in a savepoint that is then released
  // stays held, so the parent, whose subtransaction id is lower, doesn't request it again. Rolling
  // back the outer savepoint forgets it.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("SAVEPOINT outer_sp"));
  ASSERT_OK(conn.Execute("SAVEPOINT inner_sp"));
  {
    auto g = expect_fastpath_acquires(1);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }
  ASSERT_OK(conn.Execute("RELEASE SAVEPOINT inner_sp"));
  {
    auto g = expect_fastpath_acquires(0);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT outer_sp"));
  {
    auto g = expect_fastpath_acquires(1);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }
  ASSERT_OK(conn.CommitTransaction());

  // A lock served without a request after releasing the savepoint that acquired it is really held.
  // This is checked last, since the conflicting exclusive request leaves exclusive intents behind
  // that disable the fastpath for a while.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("SAVEPOINT inner_sp"));
  ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  ASSERT_OK(conn.Execute("RELEASE SAVEPOINT inner_sp"));
  {
    auto g = expect_fastpath_acquires(0);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.Execute("SET lock_timeout = '2s'"));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_NOK_STR_CONTAINS(
      conn2.Execute("LOCK TABLE test IN ACCESS EXCLUSIVE MODE"), "lock timeout");
  ASSERT_OK(conn2.RollbackTransaction());
  ASSERT_OK(conn.CommitTransaction());
}

// If DocDB aborts the transaction, its lock owner registration is cleared and its locks are
// released. A lock tracked as held by the transaction must then not be served without a request.
TEST_F(PgObjectLocksFastpathTest, TestRepeatedLockRequestAfterRemoteAbort) {
  google::SetVLOGLevel("pg_client_session*", 1);
  constexpr auto kRelationSizeQuery = "SELECT pg_relation_size('test'::regclass)";
  auto& metric_entity = cluster_->mini_tablet_server(0)->metric_entity();
  auto num_lock_requests = [&metric_entity] {
    return metric_entity.FindOrNull<FunctionGauge<uint64_t>>(
               METRIC_object_locking_fastpath_pg_acquires)->value() +
           metric_entity.FindOrNull<FunctionGauge<uint64_t>>(
               METRIC_object_locking_fastpath_tserver_acquires)->value() +
           metric_entity.FindOrNull<Counter>(METRIC_object_locking_lock_acquires)->value();
  };

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch(kRelationSizeQuery));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // A write makes the session's lock owner transaction its distributed transaction.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1)"));
  ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  {
    auto g = ExpectMetricIncrease<FunctionGauge<uint64_t>>(
        METRIC_object_locking_fastpath_pg_acquires, /*delta=*/0);
    ASSERT_OK(conn.Fetch(kRelationSizeQuery));
  }

  auto txn_id = ASSERT_RESULT(
      conn.FetchRow<std::string>("SELECT yb_get_current_transaction()::text"));
  auto conn2 = ASSERT_RESULT(Connect());
  auto log_waiter = StringWaiterLogSink("Clearing lock owner registration for remote aborted txn");
  ASSERT_TRUE(ASSERT_RESULT(
      conn2.FetchRow<bool>(Format("SELECT yb_cancel_transaction('$0')", txn_id))));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(10 * kTimeMultiplier)));

  // The lock must be requested again rather than served from the tracked locks. The statement
  // then fails when its write is prepared on the aborted transaction.
  const auto requests_before = num_lock_requests();
  ASSERT_NOK(conn.Execute("INSERT INTO test SELECT pg_relation_size('test'::regclass)"));
  ASSERT_GT(num_lock_requests(), requests_before);
  ASSERT_OK(conn.RollbackTransaction());
}

class PgObjectLocksWithConcurrentDdl : public PgObjectLocksTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_enable_concurrent_ddl=true");
    opts->extra_tserver_flags.emplace_back(
        "--wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms=8000");
    opts->extra_tserver_flags.emplace_back(
        "--wait_for_ysql_backends_catalog_version_client_master_rpc_margin_ms=2000");
    opts->extra_tserver_flags.emplace_back(
        "--tablet_validator_retain_delete_markers_validation_period_sec=5");
  }
};

TEST_F_EX(
    PgObjectLocksTest, TestConcurrentDdlSyncReleaseForGlobalLocksAndDdls,
    PgObjectLocksWithConcurrentDdl) {
  testSyncReleaseForGlobalLocksAndDdls();
}

// Assert that we omit the partitions marked as pending_detach (partitions being detached
// with DETACH PARTITION CONCURRENTLY) from the list of partitions that connections see.
TEST_F_EX(
    PgObjectLocksTest, TestDetachConcurrentlyRICheckRepeatableRead,
    PgObjectLocksWithConcurrentDdl) {
  auto setup_conn = ASSERT_RESULT(Connect());
  // Create a partitioned table that will be the PK (referenced) side of the FK.
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE pk_parent (id INT NOT NULL) PARTITION BY RANGE (id)"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE pk_part1 PARTITION OF pk_parent FOR VALUES FROM (1) TO (100)"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE pk_part2 PARTITION OF pk_parent FOR VALUES FROM (100) TO (200)"));
  ASSERT_OK(setup_conn.Execute("ALTER TABLE pk_parent ADD PRIMARY KEY (id)"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO pk_parent VALUES (50)"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE fk_child (id INT, pk_id INT REFERENCES pk_parent(id))"));

  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  auto row = ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT id FROM pk_parent WHERE id = 50"));
  LOG(INFO) << "conn1 snapshot established, read id=" << row;
  // Write a row into pk_part1 (the partition about to be detached) from conn1's txn.
  ASSERT_OK(conn1.Execute("INSERT INTO pk_parent VALUES (60)"));

  // conn3 is on the same tserver as conn1.
  auto conn3 = ASSERT_RESULT(Connect());
  constexpr auto kCatalogVersionQuery =
      "SELECT catalog_version FROM pg_stat_activity WHERE pid = pg_backend_pid()";
  const auto initial_catalog_version =
      ASSERT_RESULT(conn3.FetchRow<int64_t>(kCatalogVersionQuery));

  auto conn2 = ASSERT_RESULT(Connect());
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn2]() {
    LOG(INFO) << "conn2: DETACH PARTITION CONCURRENTLY starting";
    auto status = conn2.Execute(
        "ALTER TABLE pk_parent DETACH PARTITION pk_part1 CONCURRENTLY");
    ASSERT_OK(status);
  });

  // Wait for Phase 1 of ALTER DETACH CONCURRENTLY to commit: inhdetachpending should be set.
  // Also wait for the catalog version bump to reach the tserver so that conn1 picks up the
  // invalidation. Otherwise conn1 could plan with a stale partdesc, and since it has written
  // in this txn, the resulting schema version mismatch on pk_part1 can't be retried.
  ASSERT_OK(LoggedWaitFor(
      [&conn3, initial_catalog_version]() -> Result<bool> {
        return VERIFY_RESULT(conn3.FetchRow<bool>(
                   "SELECT EXISTS("
                   "  SELECT 1 FROM pg_inherits WHERE inhdetachpending = true)")) &&
               VERIFY_RESULT(conn3.FetchRow<int64_t>(kCatalogVersionQuery)) >
                   initial_catalog_version;
      },
      30s * kTimeMultiplier,
      "Wait for partition to be marked as detach pending"));

  // The pending-detach partition is no longer visible to conn1's RR snapshot.
  // This is YB specific logic where we violate RR semantics, but it seems
  // necessary to avoid violating RI checks, and also to prevent new connections
  // that started after partition marked as pending detach from seeing it.
  auto select_result = ASSERT_RESULT(
      conn1.FetchRows<int32_t>("SELECT id FROM pk_parent WHERE id = 50"));
  ASSERT_TRUE(select_result.empty())
      << "Expected id=50 to not be visible after partition marked as pending detach";

  // conn1 also doesn't see its own write made to the pending-detach partition when reading
  // through the parent. This is again YB specific logic where we violate the read-your-own-writes
  // guarantee. The row is still visible when reading the partition directly.
  select_result = ASSERT_RESULT(
      conn1.FetchRows<int32_t>("SELECT id FROM pk_parent WHERE id = 60"));
  ASSERT_TRUE(select_result.empty())
      << "Expected conn1's own write id=60 to not be visible through the parent after "
      << "partition marked as pending detach";
  row = ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT id FROM pk_part1 WHERE id = 60"));
  ASSERT_EQ(row, 60);

  // RI check correctly rejected the insert -- the partition was properly omitted.
  ASSERT_NOK(conn1.Execute("INSERT INTO fk_child VALUES (1, 50)"));
  ASSERT_OK(conn1.Execute("ROLLBACK"));
  thread_holder.JoinAll();
}

// In YB, CREATE INDEX acquires session locks against the session level txn's by bumping up the
// active subtxn id, and the releases all those locks at the end by rolling back the subtxn.
// The below test asserts that consectuive CREATE INDEX from the same session don't deadlock
// when there's another waiting txn on the create index. Also, it asserts that the session
// advisory locks taken are still honored (as they are tagged to the same session level txn).
TEST_F_EX(
    PgObjectLocksTest, YB_DISABLE_TEST_IN_SANITIZERS(ConsecutiveCreateIndexDontDeadlock),
    PgObjectLocksWithConcurrentDdl) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);
  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));

  ASSERT_OK(conn1.Execute("CREATE TABLE test(k int primary key, v int, v1 int)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test select i,i,i from generate_series(1, 100) as i"));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_before_release", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("vmodule", "object_lock_manager=1"));
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(1)"));

  LogWaiter log_waiter1(ts1, "Pausing due to flag TEST_pause_session_lock_before_release");
  auto status_future1 = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("CREATE INDEX test_idx on test(v)");
  });
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 30)));

  LogWaiter log_waiter2(cluster_->GetLeaderMaster(), "added to wait-queue");
  auto status_future2 = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Execute("begin transaction isolation level repeatable read"));
    return conn2.Execute("LOCK TABLE test in ACCESS EXCLUSIVE mode");
  });
  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_before_release", "false"));
  ASSERT_OK(status_future1.get());
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(2)"));

  LogWaiter log_waiter3(cluster_->GetLeaderMaster(), "added to wait-queue");
  auto status_future3 = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("CREATE INDEX test_idx2 on test(v1)");
  });
  ASSERT_OK(log_waiter3.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  ASSERT_OK(status_future2.get());
  ASSERT_OK(conn2.Execute("ALTER TABLE test add column v2 int"));
  ASSERT_OK(conn2.CommitTransaction());
  ASSERT_OK(status_future3.get());
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(2)"));
  auto num_locks = ASSERT_RESULT(
      conn1.FetchRow<PGUint64>("select count(*) from pg_locks where locktype=\'advisory\'"));
  ASSERT_EQ(num_locks, 3);
}

// Assert that REFRESH MATERIALIZED VIEW when run in concurrent to CREATE INDEX CONCURRENTLY
// on the same mv relation gets blocked and doesn't progress until the create index commits
// the internal transaction in phase 3. Regression test to catch a bug where refresh mv
// wrongly resumed after the SHARE session lock on the mv relation was released in create
// index phase 3 but before its commit.
TEST_F_EX(
    PgObjectLocksTest, TxnLocksGoToTServerWhenSessionLockIsSoleOwner,
    PgObjectLocksWithConcurrentDdl) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);
  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  auto conn2 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts2));
  auto pg_locks_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));

  ASSERT_OK(conn1.Execute("create table test(k int primary key, v1 int, v2 int)"));
  ASSERT_OK(conn1.Execute("insert into test select i,i,i from generate_series(1, 10) as i"));
  ASSERT_OK(conn1.Execute("create materialized view test_mv as select k, v1 from test"));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_before_release", "true"));

  LogWaiter log_waiter(ts1, "Pausing due to flag TEST_pause_session_lock_before_release");
  auto status_future1 = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("create unique index test_mv_idx on test_mv(v1)");
  });
  ASSERT_OK(log_waiter.WaitFor(20s * kTimeMultiplier));

  auto status_future2 = std::async(std::launch::async, [&]() -> Status {
    return conn2.Execute("refresh materialized view test_mv");
  });

  const auto waiting_locks_query = "select count(*) from pg_locks where not granted";
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    const auto num_waiting_locks =
        VERIFY_RESULT(pg_locks_conn.FetchRow<PGUint64>(waiting_locks_query));
    return num_waiting_locks >= 1;
  }, 10s * kTimeMultiplier, "REFRESH MV should have been blocked, but wasn't???"));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_after_release", "true"));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_before_release", "false"));

  const auto granted_locks_query =
      "select count(*) from pg_locks where granted and mode = \'ShareUpdateExclusiveLock\'";
  EXPECT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(pg_locks_conn.FetchRow<PGUint64>(granted_locks_query)) == 1;
  }, 5s * kTimeMultiplier, "Timed out waiting for session locks to be released"));
  EXPECT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(pg_locks_conn.FetchRow<PGUint64>(waiting_locks_query)) == 1;
  }, 5s * kTimeMultiplier, "REFRESH MV should still stay blocked, but wasn't???"));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_session_lock_after_release", "false"));
  ASSERT_OK(status_future1.get());
  ASSERT_OK(status_future2.get());
}

TEST_F_EX(
    PgObjectLocksTest, CreateIndexDoesntDeadlockWithTruncate, PgObjectLocksWithConcurrentDdl) {
  const auto ts1_idx = 1;
  const auto ts2_idx = 2;
  auto* ts1 = cluster_->tablet_server(ts1_idx);
  auto* ts2 = cluster_->tablet_server(ts2_idx);

  auto conn1 = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(conn1.Execute("CREATE TABLE test(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (0, 0)"));

  // Pause CREATE INDEX at the first WaitForLockers (start of phase 2).
  ASSERT_OK(cluster_->SetFlag(
      ts2, "TEST_pause_wait_for_lockers", "true"));

  LogWaiter log_waiter1(
      ts2, "Pausing due to flag TEST_pause_wait_for_lockers");
  auto create_index_future = std::async(std::launch::async, [&]() {
    auto conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    return conn.Execute("CREATE INDEX idx ON test(v)");
  });
  ASSERT_OK(log_waiter1.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  // Refresh conn1's backend catalog version to V1.
  ASSERT_OK(conn1.Fetch("SELECT * FROM test"));

  // TRUNCATE blocks on the ACCESS EXCLUSIVE lock which conflicts with CREATE INDEX's lock.
  // The backend's catalog_version is V1 at this point.
  auto* leader_master = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(
    leader_master, "vmodule", "object_lock_manager*=1"));
  LogWaiter log_waiter2(
      leader_master, "added to wait-queue on");
  auto truncate_future = std::async(std::launch::async, [&]() -> Status {
    return conn1.Execute("TRUNCATE test");
  });
  ASSERT_OK(log_waiter2.WaitFor(MonoDelta::FromSeconds(kTimeMultiplier * 10)));

  ASSERT_OK(cluster_->SetFlag(
      ts2, "TEST_pause_wait_for_lockers", "false"));

  ASSERT_OK(create_index_future.get());
  ASSERT_OK(truncate_future.get());
}

TEST_F_EX(
    PgObjectLocksTest, WaitForLockersParticipatesInDeadlockDetection,
    PgObjectLocksWithConcurrentDdl) {
  auto* ts1 = cluster_->tablet_server(1);
  auto* ts2 = cluster_->tablet_server(2);
  ASSERT_OK(cluster_->SetFlagOnTServers("refresh_waiter_timeout_ms", "5000"));

  auto setup_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(setup_conn.Execute("CREATE TABLE parent(k INT PRIMARY KEY)"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE child(k INT PRIMARY KEY, parent_k INT REFERENCES parent(k))"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO parent VALUES (1)"));
  const auto child_oid =
      ASSERT_RESULT(setup_conn.FetchRow<PGOid>("SELECT 'child'::regclass::oid"));

  ASSERT_OK(cluster_->SetFlag(ts2, "TEST_pause_wait_for_lockers", "true"));
  LogWaiter wait_for_lockers_waiter(
      ts2, "Pausing due to flag TEST_pause_wait_for_lockers");
  auto create_index_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts2));
    RETURN_NOT_OK(conn.Execute("SET statement_timeout = '60s'"));
    return conn.Execute("CREATE INDEX child_parent_k_idx ON child(parent_k)");
  });
  ASSERT_OK(wait_for_lockers_waiter.WaitFor(10s * kTimeMultiplier));

  auto insert_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(insert_conn.Execute("SET statement_timeout = '30s'"));
  ASSERT_OK(insert_conn.Execute("SET yb_max_query_layer_retries = 0"));
  ASSERT_OK(insert_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(insert_conn.Fetch("SELECT * FROM child"));

  auto drop_future = std::async(std::launch::async, [&]() -> Status {
    auto conn = VERIFY_RESULT(LibPqTestBase::ConnectToTs(*ts1));
    RETURN_NOT_OK(conn.Execute("SET statement_timeout = '30s'"));
    RETURN_NOT_OK(conn.Execute("SET yb_max_query_layer_retries = 0"));
    return conn.Execute("DROP TABLE parent CASCADE");
  });

  auto observer_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(observer_conn.FetchRow<PGUint64>(
        Format("SELECT count(*) FROM pg_locks "
               "WHERE relation = $0 AND NOT granted "
               "AND mode = 'AccessExclusiveLock'", child_oid))) > 0;
  }, 10s * kTimeMultiplier, "DROP should wait for CREATE INDEX's child-table lock"));

  auto insert_future = std::async(std::launch::async, [&]() -> Status {
    auto status = insert_conn.Execute("INSERT INTO child VALUES (1, 1)");
    if (!status.ok()) {
      WARN_NOT_OK(insert_conn.RollbackTransaction(), "Failed to roll back INSERT transaction");
      return status;
    }
    return insert_conn.CommitTransaction();
  });
  SleepFor(1s * kTimeMultiplier);
  ASSERT_EQ(insert_future.wait_for(0s), std::future_status::timeout);

  ASSERT_OK(cluster_->SetFlag(ts2, "TEST_pause_wait_for_lockers", "false"));
  ASSERT_OK(WaitFor([&]() {
    return create_index_future.wait_for(0s) == std::future_status::ready;
  }, 40s * kTimeMultiplier, "CREATE INDEX should complete after deadlock detection"));
  ASSERT_OK(create_index_future.get());
  ASSERT_OK(WaitFor([&]() {
    return drop_future.wait_for(0s) == std::future_status::ready &&
           insert_future.wait_for(0s) == std::future_status::ready;
  }, 20s * kTimeMultiplier, "DROP and INSERT should complete after deadlock detection"));
  auto drop_status = drop_future.get();
  auto insert_status = insert_future.get();
  ASSERT_TRUE(drop_status.ok() ^ insert_status.ok())
      << "drop_status: " << drop_status << ", insert_status: " << insert_status;
  if (!drop_status.ok()) {
    LOG(INFO) << "DROP failed with: " << drop_status;
  }
  if (!insert_status.ok()) {
    LOG(INFO) << "INSERT failed with: " << insert_status;
  }
}

YB_STRONGLY_TYPED_BOOL(Colocated);

// Parameterized over colocated vs non-colocated so we cover both the separate index-read path
// and the embedded index_request path used for colocated secondary indexes.
class PgObjectLocksWaitForBackendsIndexValid
    : public PgObjectLocksWithConcurrentDdl,
      public ::testing::WithParamInterface<Colocated> {
 protected:
  bool IsColocated() const {
    return GetParam();
  }

  const char* TestDatabase() const {
    return IsColocated() ? "colocated_db" : "yugabyte";
  }

  Result<PGConn> ConnectToTestDb(const ExternalTabletServer& ts) {
    return LibPqTestBase::ConnectToTsForDB(ts, TestDatabase());
  }

  void TestWaitForBackendsBeforeMarkingIndexValid() {
    const auto ts1_idx = 1;
    const auto ts2_idx = 2;
    auto* ts1 = cluster_->tablet_server(ts1_idx);
    auto* ts2 = cluster_->tablet_server(ts2_idx);

    if (IsColocated()) {
      auto setup_conn = ASSERT_RESULT(LibPqTestBase::ConnectToTs(*ts1));
      ASSERT_OK(setup_conn.ExecuteFormat(
          "CREATE DATABASE $0 WITH colocation=true", TestDatabase()));
    }

    auto conn1 = ASSERT_RESULT(ConnectToTestDb(*ts1));
    ASSERT_OK(conn1.ExecuteFormat(
        "CREATE TABLE test(k INT PRIMARY KEY, v INT)$0",
        IsColocated() ? " WITH (colocated=true)" : ""));
    ASSERT_OK(conn1.Execute("INSERT INTO test SELECT i,i from generate_series(1, 10) as i"));

    ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_compute_safe_time_for_backfill_read", "true"));
    ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_metadata_backfill_done", "true"));
    ASSERT_OK(cluster_->SetFlagOnTServers(
        "TEST_tablet_validator_disable_metadata_backfill_done", "true"));

    LogWaiter log_waiter_pause(
        cluster_->GetLeaderMaster(),
        "Pausing due to flag TEST_pause_compute_safe_time_for_backfill_read");
    auto create_index_future = std::async(std::launch::async, [&]() {
      auto conn = VERIFY_RESULT(ConnectToTestDb(*ts2));
      return conn.Execute("CREATE INDEX idx ON test(v)");
    });
    ASSERT_OK(log_waiter_pause.WaitFor(30s * kTimeMultiplier));

    // Start a repeatable read txn to force read time < backfill read safe time
    auto conn_rr = ASSERT_RESULT(ConnectToTestDb(*ts1));
    ASSERT_OK(conn_rr.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
    ASSERT_OK(conn_rr.FetchMatrix("SELECT * FROM test WHERE v = 1", 1 /* rows */, 2 /* columns */));
    const auto read_time_us = ASSERT_RESULT(conn_rr.FetchRow<PGUint64>(
        "SELECT ((EXTRACT (EPOCH FROM CURRENT_TIMESTAMP))*1000000)::bigint"));

    // Sleep to avoid read restart error on the next select for conn_rr
    SleepFor(1s * kTimeMultiplier);
    // In a different session, delete the key. The backfill won't see this delete if it picks
    // a safe time after this point but the repeatable read txn still has an older snapshot.
    ASSERT_OK(conn1.Execute("DELETE FROM test WHERE k = 1"));

    ASSERT_OK(cluster_->SetFlag(ts1, "vmodule", "tablet_service=4"));
    LogWaiter log_waiter_backends(
        ts1, "Pausing due to flag TEST_pause_wait_for_ysql_backends_catalog_version");
    ASSERT_OK(cluster_->SetFlag(ts1, "TEST_pause_wait_for_ysql_backends_catalog_version", "true"));
    ASSERT_OK(cluster_->SetFlag(
      cluster_->GetLeaderMaster(), "TEST_pause_compute_safe_time_for_backfill_read", "false"));
    ASSERT_OK(log_waiter_backends.WaitFor(10s * kTimeMultiplier));

    // Assert that the read doesn't hit a schema mismatch error.
    ASSERT_OK(conn_rr.FetchMatrix("SELECT * FROM test WHERE v = 1", 1 /* rows */, 2 /* columns */));

    LogWaiter log_lagging_backends(ts1, "Some backends are behind: ");
    ASSERT_OK(cluster_->SetFlag(ts1, "TEST_pause_wait_for_ysql_backends_catalog_version", "false"));

    // The WaitForYsqlBackends call (before marking index valid) should see the repeatable read
    // txn as lagging since its catalog_version is behind the latest version.
    ASSERT_OK(log_lagging_backends.WaitFor(30s * kTimeMultiplier));
    ASSERT_OK(create_index_future.get());

    ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet_rpc=4"));
    LogWaiter log_waiter_failed_read(ts1, "birth time not yet finalized locally");
    auto status_future = std::async(std::launch::async, [&]() {
      return conn_rr.FetchMatrix("SELECT * FROM test WHERE v = 1", 1 /* rows */, 2 /* columns */);
    });
    ASSERT_OK(log_waiter_failed_read.WaitFor(5s * kTimeMultiplier));
    ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "tablet_rpc=0"));
    ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_metadata_backfill_done", "false"));
    ASSERT_OK(cluster_->SetFlagOnTServers(
        "TEST_tablet_validator_disable_metadata_backfill_done", "false"));
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return status_future.wait_for(0s) == std::future_status::ready;
    }, 10s * kTimeMultiplier, "Timed out waiting for read to fail"));
    ASSERT_NOK_STR_CONTAINS(status_future.get(), "Query read time < index birth time");
    ASSERT_OK(conn_rr.Execute("ROLLBACK"));

    // Reading as of the pre index creation time should not use the index (catalog/read time is
    // before the index birth time) and should still see the row deleted after that snapshot.
    auto conn_rt = ASSERT_RESULT(ConnectToTestDb(*ts1));
    ASSERT_OK(conn_rt.ExecuteFormat("SET yb_read_time TO $0", read_time_us));
    const auto query = "SELECT * FROM test WHERE v = 1";
    ASSERT_FALSE(ASSERT_RESULT(conn_rt.HasIndexScan(query)));
    ASSERT_OK(conn_rt.FetchMatrix(query, 1 /* rows */, 2 /* columns */));
  }
};

INSTANTIATE_TEST_CASE_P(
    Colocation, PgObjectLocksWaitForBackendsIndexValid,
    ::testing::Values(Colocated::kFalse, Colocated::kTrue),
    [](const ::testing::TestParamInfo<Colocated>& info) {
      return info.param ? "Colocated" : "NonColocated";
    });

TEST_P(PgObjectLocksWaitForBackendsIndexValid, WaitForBackendsBeforeMarkingIndexValid) {
  TestWaitForBackendsBeforeMarkingIndexValid();
}

class PgObjectLocksTestFullInval : public PgObjectLocksTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_max_invalidation_message_queue_size=0");
  }
};

TEST_F_EX(PgObjectLocksTest, ConcurrentAlterSelectFullInvalidation, PgObjectLocksTestFullInval) {
  testConcurrentAlterSelect(false);
}

TEST_F_EX(
    PgObjectLocksTest, ConcurrentAlterSelectFreshCacheFullInvalidation,
    PgObjectLocksTestFullInval) {
  testConcurrentAlterSelect(true);
}

TEST_F_EX(PgObjectLocksTest, ConcurrentAlterSelectConcurrentDdl, PgObjectLocksWithConcurrentDdl) {
  testConcurrentAlterSelect(false);
}

TEST_F_EX(
    PgObjectLocksTest, ConcurrentAlterSelectFreshCacheConcurrentDdl,
    PgObjectLocksWithConcurrentDdl) {
  testConcurrentAlterSelect(true);
}

class PgObjectLocksGlobalLockPromotionTest : public client::GeoTransactionsTestBase,
                                             public ::testing::WithParamInterface<bool> {
 protected:
  static constexpr auto kStatementTimeoutMs = 40000;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_perform_ignore_pg_is_region_local) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_auto_create_local_transaction_tables) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_auto_promote_nonlocal_transactions_to_global) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tablespace_based_transaction_placement) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_tablespace_based_transaction_placement) = true;
    // Postgres inherits non-default flags at postmaster start.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = GetParam();
    client::GeoTransactionsTestBase::SetUp();
  }

  Status SetupPromotionCluster() {
    SetupTablespaces();
    auto conn = VERIFY_RESULT(Connect());
    auto version = GetCurrentVersion();
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE t1_1 (k INT PRIMARY KEY, v INT) TABLESPACE tablespace1"));
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE t1_2 (k INT PRIMARY KEY, v INT) TABLESPACE tablespace1"));
    version = WaitForStatusTabletsVersionForCreate(version);

    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE t2_1 (k INT PRIMARY KEY, v INT) TABLESPACE tablespace2"));
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE t2_2 (k INT PRIMARY KEY, v INT) TABLESPACE tablespace2"));
    WaitForStatusTabletsVersionForCreate(version);

    RETURN_NOT_OK(conn.Execute("INSERT INTO t1_1 VALUES (1, 0), (2, 0)"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO t1_2 VALUES (1, 0)"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO t2_1 VALUES (1, 0)"));
    RETURN_NOT_OK(conn.Execute("INSERT INTO t2_2 VALUES (1, 0)"));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_force_global_transactions) = false;
    return Status::OK();
  }

  Status PrepareLocalSession(PGConn& conn) {
    RETURN_NOT_OK(conn.Execute("SET yb_force_tablespace_locality = true"));
    for (const auto* table : {"t1_1", "t1_2", "t2_1", "t2_2"}) {
      RETURN_NOT_OK(WarmupTablespaceCache(conn, table));
    }
    return Status::OK();
  }

  // op_a and op_b run concurrently. Deadlock detection must abort one of them.
  template <typename FnA, typename FnB>
  Status ExpectExactlyOneSucceedsWithDeadlock(
      PGConn& conn_a, PGConn& conn_b, FnA&& op_a, FnB&& op_b,
      MonoDelta deadlock_wait = 10s * kTimeMultiplier) {
    RETURN_NOT_OK(conn_a.ExecuteFormat("SET statement_timeout = $0", kStatementTimeoutMs));
    RETURN_NOT_OK(conn_b.ExecuteFormat("SET statement_timeout = $0", kStatementTimeoutMs));
    google::SetVLOGLevel("deadlock_detector", 1);
    StringWaiterLogSink deadlock_waiter("aborted due to a deadlock");
    auto status_a = std::async(std::launch::async, [&]() -> Status {
      auto s = op_a();
      auto commit_status = conn_a.Execute("COMMIT");
      return s.ok() ? commit_status : s;
    });
    auto status_b = std::async(std::launch::async, [&]() -> Status {
      auto s = op_b();
      auto commit_status = conn_b.Execute("COMMIT");
      return s.ok() ? commit_status : s;
    });
    RETURN_NOT_OK(deadlock_waiter.WaitFor(deadlock_wait));
    RETURN_NOT_OK(WaitFor(
        [&] {
          return status_a.wait_for(0s) == std::future_status::ready &&
                 status_b.wait_for(0s) == std::future_status::ready;
        },
        MonoDelta::FromMilliseconds(kStatementTimeoutMs * 2),
        "Timed out waiting for both statements"));
    const auto result_a = status_a.get();
    const auto result_b = status_b.get();
    if (result_a.ok() == result_b.ok()) {
      return STATUS_FORMAT(
          IllegalState, "expected exactly one success, a: $0, b: $1", result_a, result_b);
    }
    return Status::OK();
  }

  Status ExpectLastTxnStatusTablet(std::string_view tablespace, client::ExpectedLocality locality) {
    auto expected = VERIFY_RESULT(GetStatusTablets(tablespace, locality));
    SCHECK(!expected.empty(), IllegalState, "No status tablets for the expected locality");
    auto last_transaction = transaction_pool_->TEST_GetLastTransaction();
    SCHECK(last_transaction, IllegalState, "No transaction recorded by the pool");
    auto metadata = last_transaction->GetMetadata(TransactionRpcDeadline()).get();
    RETURN_NOT_OK(metadata);
    SCHECK(
        std::find(expected.begin(), expected.end(), metadata->status_tablet) != expected.end(),
        IllegalState, "status tablet $0 is not $1 for $2", metadata->status_tablet, locality,
        tablespace);
    return Status::OK();
  }
};

INSTANTIATE_TEST_SUITE_P(
    , PgObjectLocksGlobalLockPromotionTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
      return info.param ? "Fastpath" : "RpcPath";
    });

TEST_P(
    PgObjectLocksGlobalLockPromotionTest, DeadlockAfterGlobalObjectLock) {
  ASSERT_OK(SetupPromotionCluster());
  auto conn_a = ASSERT_RESULT(Connect());
  auto conn_b = ASSERT_RESULT(Connect());
  ASSERT_OK(PrepareLocalSession(conn_a));
  ASSERT_OK(PrepareLocalSession(conn_b));

  ASSERT_OK(conn_a.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_b.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // Both transactions start tablespace-local in region 1.
  ASSERT_OK(conn_a.Execute("UPDATE t1_1 SET v = v + 1 WHERE k = 2"));
  ASSERT_OK(conn_b.Execute("UPDATE t1_1 SET v = v + 1 WHERE k = 1"));
  // Promotes transaction a. t1_2's exclusive lock is what b will wait for.
  ASSERT_OK(conn_a.Execute("LOCK TABLE t1_2 IN ACCESS EXCLUSIVE MODE"));
  ASSERT_OK(conn_a.Execute("UPDATE t2_1 SET v = v + 1 WHERE k = 1"));

  ASSERT_OK(ExpectExactlyOneSucceedsWithDeadlock(
      conn_a, conn_b,
      [&]() -> Status {
        RETURN_NOT_OK(conn_a.Execute("UPDATE t1_1 SET v = v + 1 WHERE k = 1"));
        return conn_a.Execute("UPDATE t2_1 SET v = v + 1 WHERE k = 1");
      },
      [&]() -> Status {
        return conn_b.Execute("LOCK TABLE t1_2 IN ACCESS EXCLUSIVE MODE");
      }));
}

TEST_P(
    PgObjectLocksGlobalLockPromotionTest,
    YB_DISABLE_TEST_IN_TSAN(AccessShareThenCrossExclusiveDeadlock)) {
  ASSERT_OK(SetupPromotionCluster());
  auto conn_a = ASSERT_RESULT(Connect());
  auto conn_b = ASSERT_RESULT(Connect());
  ASSERT_OK(PrepareLocalSession(conn_a));
  ASSERT_OK(PrepareLocalSession(conn_b));

  ASSERT_OK(conn_a.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_b.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // A is tablespace-local to region 1, B to region 2. ACCESS SHARE stays on the tserver.
  ASSERT_OK(conn_a.Execute("LOCK TABLE t1_1 IN ACCESS SHARE MODE"));
  ASSERT_OK(conn_b.Execute("LOCK TABLE t2_1 IN ACCESS SHARE MODE"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_refresh_waiter_timeout_ms) = 10000;
  ASSERT_OK(ExpectExactlyOneSucceedsWithDeadlock(
      conn_a, conn_b,
      [&]() -> Status {
        return conn_a.Execute("LOCK TABLE t2_1 IN ACCESS EXCLUSIVE MODE");
      },
      [&]() -> Status {
        return conn_b.Execute("LOCK TABLE t1_1 IN ACCESS EXCLUSIVE MODE");
      },
      20s * kTimeMultiplier));
}

TEST_P(PgObjectLocksGlobalLockPromotionTest, CatalogLocksDoNotPromote) {
  ASSERT_OK(SetupPromotionCluster());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(PrepareLocalSession(conn));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("UPDATE t1_1 SET v = v + 1 WHERE k = 1"));
  ASSERT_RESULT(conn.Fetch("SELECT proname FROM pg_proc LIMIT 1"));
  ASSERT_OK(ExpectLastTxnStatusTablet("tablespace1", client::ExpectedLocality::kLocal));
  ASSERT_OK(conn.CommitTransaction());
}

TEST_P(PgObjectLocksGlobalLockPromotionTest, MasterAndTserverOlmDeadlock) {
  ASSERT_OK(SetupPromotionCluster());
  auto conn_a = ASSERT_RESULT(Connect());
  auto conn_b = ASSERT_RESULT(Connect());
  ASSERT_OK(PrepareLocalSession(conn_a));
  ASSERT_OK(PrepareLocalSession(conn_b));

  ASSERT_OK(conn_a.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn_b.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  // Both stay tablespace-local. A's ACCESS SHARE is the tserver lock B will block on.
  ASSERT_OK(conn_a.Execute("LOCK TABLE t1_1 IN ACCESS SHARE MODE"));
  ASSERT_OK(conn_b.Execute("LOCK TABLE t2_1 IN ACCESS SHARE MODE"));

  // The exclusive locks are what promote each transaction. B's lock on t2_2 is granted first, so
  // A's request waits on the master's lock manager. B's lock on t1_1 then passes the master and
  // waits for A's ACCESS SHARE on the tserver, which must use A's post-promotion status tablet.
  std::promise<void> b_holds_exclusive;
  auto b_granted = b_holds_exclusive.get_future();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_refresh_waiter_timeout_ms) = 10000;
  ASSERT_OK(ExpectExactlyOneSucceedsWithDeadlock(
      conn_a, conn_b,
      [&]() -> Status {
        b_granted.wait();
        return conn_a.Execute("LOCK TABLE t2_2 IN ACCESS EXCLUSIVE MODE");
      },
      [&]() -> Status {
        auto s = conn_b.Execute("LOCK TABLE t2_2 IN ACCESS EXCLUSIVE MODE");
        b_holds_exclusive.set_value();
        RETURN_NOT_OK(s);
        return conn_b.Execute("LOCK TABLE t1_1 IN ACCESS EXCLUSIVE MODE");
      },
      20s * kTimeMultiplier));
}

class PgObjectLocksNotifyTest : public PgObjectLocksTest {
 protected:
  struct NotifyAfterCatalogChangeOptions {
    // The listener looks up t2 first, caching the miss.
    bool lookup_before_create = false;
    // Runs on ts1 and inserts marker_name into deployments.
    std::string writer_sql;
    std::string marker_name;
    // A plain NOTIFY is sent from ts1 once the marker row is visible on ts2.
    bool notify_after_marker = false;
    // The notification must arrive only after ts2's release is unblocked.
    bool expect_held = false;
    bool read_t2 = true;
  };

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgObjectLocksTest::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_yb_enable_listen_notify=true");
    opts->extra_master_flags.emplace_back("--ysql_yb_enable_listen_notify=true");
  }

  // A listener on ts2 must see the catalog changes of the transaction that notified it. ts2 gets
  // the writer's catalog version only once its lock release is unblocked.
  void TestNotifyAfterCatalogChange(const NotifyAfterCatalogChangeOptions& options);

  Result<PGConn> ConnectWriterAndWaitForNotifyReady(ExternalTabletServer* ts) {
    auto writer = VERIFY_RESULT(ConnectToTs(*ts));
    RETURN_NOT_OK(writer.Execute("CREATE TABLE deployments (name TEXT)"));
    RETURN_NOT_OK(WaitForListenNotifyReady(writer));
    return writer;
  }

  // Keeps ts behind on catalog versions until TEST_fail_release_object_locks is cleared.
  Result<ScopeExit<std::function<void()>>> BlockCatalogVersionOn(ExternalTabletServer* ts) {
    RETURN_NOT_OK(
        cluster_->SetFlag(ts, "TEST_tserver_disable_catalog_refresh_on_heartbeat", "true"));
    RETURN_NOT_OK(
        cluster_->SetFlag(ts, "TEST_fail_release_object_locks_on_tserver_uuid", ts->uuid()));
    RETURN_NOT_OK(cluster_->SetFlag(ts, "TEST_fail_release_object_locks", "true"));
    return ScopeExit<std::function<void()>>([this, ts] {
      WARN_NOT_OK(
          cluster_->SetFlag(ts, "TEST_fail_release_object_locks", "false"), "Failed to reset flag");
      WARN_NOT_OK(
          cluster_->SetFlag(ts, "TEST_fail_release_object_locks_on_tserver_uuid", ""),
          "Failed to reset flag");
      WARN_NOT_OK(
          cluster_->SetFlag(ts, "TEST_tserver_disable_catalog_refresh_on_heartbeat", "false"),
          "Failed to reset flag");
    });
  }

  static Status WaitForNotification(PGConn& listener) {
    return WaitFor(
        [&listener]() -> Result<bool> { return listener.HasNotification(); },
        90s * kTimeMultiplier, "notification");
  }

  static std::string CatalogVersionWaitLog(int pid) {
    return Format("[$0] LOG:  waiting for shared catalog version to reach", pid);
  }
};

void PgObjectLocksNotifyTest::TestNotifyAfterCatalogChange(
    const NotifyAfterCatalogChangeOptions& options) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  auto writer = ASSERT_RESULT(ConnectWriterAndWaitForNotifyReady(ts1));

  // Connect before ts2 goes stale: a new connection waits for the latest catalog version.
  auto notifier = ASSERT_RESULT(ConnectToTs(*ts1));
  auto listener = ASSERT_RESULT(ConnectToTs(*ts2));
  auto observer = ASSERT_RESULT(ConnectToTs(*ts2));
  const auto listener_pid = listener.BackendPID();
  ASSERT_OK(listener.Execute("LISTEN ch"));
  if (options.lookup_before_create) {
    ASSERT_NOK(listener.Fetch("SELECT * FROM t2"));
  }
  LogWaiter listener_waiting(ts2, CatalogVersionWaitLog(listener_pid));

  auto reset_flags = ASSERT_RESULT(BlockCatalogVersionOn(ts2));

  const auto marker_count_query =
      Format("SELECT COUNT(*) FROM deployments WHERE name = '$0'", options.marker_name);
  std::atomic<bool> release_unblocked{false};
  std::atomic<bool> arrived{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&writer, &options] {
    ASSERT_OK(writer.Execute(options.writer_sql));
  });
  thread_holder.AddThreadFunctor(
      [this, ts2, &observer, &notifier, &options, &marker_count_query, &release_unblocked,
       &arrived, &listener_waiting] {
        // observer reads only deployments: a lock on the new table would wait for the release.
        ASSERT_OK(WaitFor(
            [&observer, &marker_count_query]() -> Result<bool> {
              return VERIFY_RESULT(observer.FetchRow<PGUint64>(marker_count_query)) == 1;
            },
            60s * kTimeMultiplier, "marker row visible on ts2"));
        if (options.notify_after_marker) {
          ASSERT_OK(notifier.Execute("NOTIFY ch"));
        }
        ASSERT_OK(WaitFor(
            [&arrived, &listener_waiting]() -> Result<bool> {
              return arrived || listener_waiting.IsEventOccurred();
            },
            90s * kTimeMultiplier, "listener waiting or notification arrived"));
        release_unblocked = true;
        ASSERT_OK(cluster_->SetFlag(ts2, "TEST_fail_release_object_locks", "false"));
      });

  ASSERT_OK(WaitForNotification(listener));
  const auto held = release_unblocked.load();
  arrived = true;
  const auto t2_status =
      options.read_t2 ? ResultToStatus(listener.Fetch("SELECT * FROM t2")) : Status::OK();
  auto marker_count = listener.FetchRow<PGUint64>(marker_count_query);
  thread_holder.JoinAll();
  const auto waited = listener_waiting.IsEventOccurred();
  LOG(INFO) << "notification held until release unblocked: " << held
            << ", listener waited for catalog version: " << waited
            << ", listener reading t2: " << t2_status
            << ", marker rows: " << AsString(marker_count);

  ASSERT_OK(t2_status);
  ASSERT_EQ(ASSERT_RESULT(std::move(marker_count)), 1U);
  ASSERT_EQ(held, options.expect_held);
  ASSERT_EQ(waited, options.expect_held);
  if (options.read_t2) {
    auto new_conn = ASSERT_RESULT(ConnectToTs(*ts2));
    ASSERT_OK(new_conn.Fetch("SELECT * FROM t2"));
  }
}

TEST_F(PgObjectLocksNotifyTest, ListenerWithCachedMissSeesRelationCreatedBeforeNotify) {
  TestNotifyAfterCatalogChange({
      .lookup_before_create = true,
      .writer_sql = "BEGIN; CREATE TABLE t2 (k INT); INSERT INTO deployments VALUES ('t2'); "
                    "NOTIFY ch; COMMIT",
      .marker_name = "t2",
      .expect_held = true,
  });
}

TEST_F(PgObjectLocksNotifyTest, ListenerWithCachedMissSeesRelationCreatedInDoBlock) {
  TestNotifyAfterCatalogChange({
      .lookup_before_create = true,
      .writer_sql = "DO $$ BEGIN CREATE TABLE t2 (k INT); INSERT INTO deployments VALUES ('t2'); "
                    "PERFORM pg_notify('ch', ''); END $$",
      .marker_name = "t2",
      .expect_held = true,
  });
}

// A notification from a transaction without DDL isn't held.
TEST_F(PgObjectLocksNotifyTest, NotifyWithoutDdlIsNotHeldForStaleCatalog) {
  TestNotifyAfterCatalogChange({
      .writer_sql = "BEGIN; CREATE TABLE t3 (k INT); INSERT INTO deployments VALUES ('t3'); COMMIT",
      .marker_name = "t3",
      .notify_after_marker = true,
      .expect_held = false,
      .read_t2 = false,
  });
}

TEST_F(PgObjectLocksNotifyTest, ListenerSeesRelationCreatedBeforeNotify) {
  TestNotifyAfterCatalogChange({
      .writer_sql = "BEGIN; CREATE TABLE t2 (k INT); INSERT INTO deployments VALUES ('t2'); "
                    "NOTIFY ch; COMMIT",
      .marker_name = "t2",
      .expect_held = true,
  });
}

// A failed catalog version read still delivers the notification.
TEST_F(PgObjectLocksNotifyTest, ListenerGetsNotificationWhenCatalogVersionReadFails) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  auto writer = ASSERT_RESULT(ConnectWriterAndWaitForNotifyReady(ts1));

  auto listener = ASSERT_RESULT(ConnectToTs(*ts2));
  ASSERT_OK(listener.Execute("SET yb_test_fail_notify_catalog_version_read = true"));
  ASSERT_OK(listener.Execute("LISTEN ch"));

  for (const auto* table : {"t2", "t3"}) {
    LogWaiter read_failed(ts2, "TEST: failed to read the catalog version");
    ASSERT_OK(writer.ExecuteFormat(
        "BEGIN; CREATE TABLE $0 (k INT); INSERT INTO deployments VALUES ('$0'); NOTIFY ch; COMMIT",
        table));
    ASSERT_OK(WaitForNotification(listener));
    ASSERT_OK(read_failed.WaitFor(30s * kTimeMultiplier));
    ASSERT_EQ(ASSERT_RESULT(listener.FetchRow<PGUint64>(
        Format("SELECT COUNT(*) FROM deployments WHERE name = '$0'", table))), 1U);
  }
}

// A waiting listener exits on SIGTERM without crashing, well before the poller's SIGKILL (10 s).
TEST_F(PgObjectLocksNotifyTest, ListenerWaitingForCatalogVersionExitsOnTerminate) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  auto writer = ASSERT_RESULT(ConnectWriterAndWaitForNotifyReady(ts1));

  auto listener = ASSERT_RESULT(ConnectToTs(*ts2));
  auto observer = ASSERT_RESULT(ConnectToTs(*ts2));
  std::string listener_notices;
  listener.SetNoticeProcessor(
      [](void* arg, const char* message) { *static_cast<std::string*>(arg) += message; },
      &listener_notices);
  const auto listener_pid = listener.BackendPID();
  ASSERT_OK(listener.Execute("LISTEN ch"));
  LogWaiter listener_waiting(ts2, CatalogVersionWaitLog(listener_pid));

  auto reset_flags = ASSERT_RESULT(BlockCatalogVersionOn(ts2));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&writer] {
    ASSERT_OK(writer.Execute("BEGIN; CREATE TABLE t2 (k INT); NOTIFY ch; COMMIT"));
  });
  ASSERT_OK(listener_waiting.WaitFor(60s * kTimeMultiplier));
  ASSERT_OK(observer.FetchFormat("SELECT pg_terminate_backend($0)", listener_pid));
  const auto closed = WaitFor(
      [&listener]() -> Result<bool> { return !listener.HasNotification().ok(); },
      10s, "listener connection closed");
  ASSERT_OK(cluster_->SetFlag(ts2, "TEST_fail_release_object_locks", "false"));
  thread_holder.JoinAll();
  LOG(INFO) << "listener closed: " << closed << ", notices: " << listener_notices;

  ASSERT_OK(closed);
  ASSERT_STR_CONTAINS(listener_notices, "FATAL:");
  // A crash would have restarted every backend on ts2.
  ASSERT_OK(observer.Fetch("SELECT 1"));
}

// A notification delivered between a statement's completion and ReadyForQuery doesn't hold the
// statement for the wait's full timeout: a cancel ends the wait.
TEST_F(PgObjectLocksNotifyTest, ListenerWaitingBeforeReadyForQueryReturnsOnCancel) {
  auto* ts1 = cluster_->tablet_server(0);
  auto* ts2 = cluster_->tablet_server(1);
  auto writer = ASSERT_RESULT(ConnectWriterAndWaitForNotifyReady(ts1));
  ASSERT_OK(writer.Execute("CREATE TABLE gate (k INT PRIMARY KEY)"));
  ASSERT_OK(writer.Execute("INSERT INTO gate VALUES (1)"));

  auto listener = ASSERT_RESULT(ConnectToTs(*ts2));
  // Its wait shows the notification has been queued.
  auto idle_listener = ASSERT_RESULT(ConnectToTs(*ts2));
  auto gate_holder = ASSERT_RESULT(ConnectToTs(*ts2));
  auto observer = ASSERT_RESULT(ConnectToTs(*ts2));
  std::string listener_notices;
  listener.SetNoticeProcessor(
      [](void* arg, const char* message) { *static_cast<std::string*>(arg) += message; },
      &listener_notices);
  const auto listener_pid = listener.BackendPID();
  ASSERT_OK(listener.Execute("LISTEN ch"));
  ASSERT_OK(idle_listener.Execute("LISTEN ch"));
  // A daemon keeps one log listener at a time.
  LogWaiter idle_listener_waiting(ts2, CatalogVersionWaitLog(idle_listener.BackendPID()));

  // A row lock: its release doesn't go through the blocked global lock release.
  ASSERT_OK(gate_holder.Execute("BEGIN"));
  ASSERT_OK(gate_holder.Fetch("SELECT k FROM gate WHERE k = 1 FOR UPDATE"));

  auto reset_flags = ASSERT_RESULT(BlockCatalogVersionOn(ts2));

  Status statement_status;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&listener, &statement_status] {
    statement_status =
        ResultToStatus(listener.Fetch("SELECT k FROM gate WHERE k = 1 FOR UPDATE"));
  });
  ASSERT_OK(WaitFor(
      [&observer, listener_pid]() -> Result<bool> {
        return VERIFY_RESULT(observer.FetchRow<PGUint64>(Format(
            "SELECT COUNT(*) FROM pg_stat_activity WHERE pid = $0 AND state = 'active'",
            listener_pid))) == 1;
      },
      30s * kTimeMultiplier, "listener blocked on the gate row"));

  ASSERT_OK(writer.Execute("BEGIN; CREATE TABLE t2 (k INT); NOTIFY ch; COMMIT"));
  ASSERT_OK(idle_listener_waiting.WaitFor(60s * kTimeMultiplier));
  LogWaiter listener_waiting(ts2, CatalogVersionWaitLog(listener_pid));
  ASSERT_OK(gate_holder.Execute("COMMIT"));
  ASSERT_OK(listener_waiting.WaitFor(60s * kTimeMultiplier));
  ASSERT_OK(observer.FetchFormat("SELECT pg_cancel_backend($0)", listener_pid));
  thread_holder.JoinAll();
  LOG(INFO) << "listener statement: " << statement_status << ", notices: " << listener_notices;

  ASSERT_OK(statement_status);
  ASSERT_TRUE(ASSERT_RESULT(listener.HasNotification()));
  // The timeout path warns with this text.
  ASSERT_STR_NOT_CONTAINS(listener_notices, "has not reached");
}

}  // namespace yb::pgwrapper
