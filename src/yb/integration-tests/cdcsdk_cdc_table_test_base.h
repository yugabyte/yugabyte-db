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


// The fixture of the CDC table tests and the helpers that the tests of every layer of the CDC
// table use: a cluster with the CDC table on, a replication slot, and SQL on pg_yb_cdc_changes.
// A layer above adds its helpers in a header of its own, in a fixture derived from this one.

#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "yb/cdc/cdc_consumer.pb.h"

#include "yb/common/common_flags.h"
#include "yb/common/entity_ids.h"
#include "yb/common/pg_types.h"

#include "yb/gutil/strings/escaping.h"
#include "yb/gutil/strings/join.h"

#include "yb/integration-tests/cdcsdk_ysql_test_base.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master_defaults.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/xcluster_poller.h"

#include "yb/util/random_util.h"
#include "yb/util/test_thread_holder.h"

DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(ysql_mark_update_packed_row);
DECLARE_bool(TEST_cdcsdk_enable_publication_scoped_replication_slots);
DECLARE_uint64(TEST_pg_auth_key);
DECLARE_int32(TEST_xcluster_simulated_lag_ms);
DECLARE_string(TEST_xcluster_simulated_lag_tablet_filter);
DECLARE_bool(yb_enable_cdc_consistent_snapshot_streams);
DECLARE_bool(ysql_yb_enable_replication_slot_consumption);
DECLARE_bool(ysql_yb_enable_replication_slot_exclusive_lock);

namespace yb::cdc {

using namespace std::literals;

// What a test of a layer above adds to a scenario of CDCSDKCdcTableTest, to check its own
// guarantee under the same events.
struct CdcTableScenarioHooks {
  // Before the events that the scenario is about. Threads added to the holder run until verify.
  std::function<void(pgwrapper::PGConn&, TestThreadHolder*)> start =
      [](pgwrapper::PGConn&, TestThreadHolder*) {};
  // While the poller of a split tablet is paused with changes left to read, all of them written
  // by the given time.
  std::function<void(pgwrapper::PGConn&, MicrosTime)> poller_paused =
      [](pgwrapper::PGConn&, MicrosTime) {};
  // In place of VerifyInserts on the table of the scenario.
  std::function<void(pgwrapper::PGConn&)> verify;
};

inline const auto kTimeout = 60s * kTimeMultiplier;
inline const std::string kNilUuid = "00000000-0000-0000-0000-000000000000";

// The attribute numbers of the columns of a table made by CreateTestTable.
inline constexpr int kIdAttnum = 1;
inline constexpr int kValueAttnum = 2;

// SQL functions that read a before or after image of the CDC table, a serialized CdcTableImagePB.
// pb_fields lists the fields of a protobuf message, with only the wire types that an image uses.
inline const std::string kImageFunctionsSql = R"#(
CREATE FUNCTION pb_fields(msg bytea) RETURNS TABLE (field int, num numeric, bytes bytea)
LANGUAGE plpgsql IMMUTABLE STRICT AS $$
DECLARE
  pos int := 0;
  b int;
  shift numeric;
  v numeric;
  wire_type int;
BEGIN
  WHILE pos < length(msg) LOOP
    v := 0;
    shift := 1;
    LOOP
      b := get_byte(msg, pos);
      pos := pos + 1;
      v := v + (b & 127) * shift;
      shift := shift * 128;
      EXIT WHEN b < 128;
    END LOOP;
    field := div(v, 8);
    wire_type := mod(v, 8);
    num := NULL;
    bytes := NULL;
    IF wire_type IN (0, 2) THEN
      v := 0;
      shift := 1;
      LOOP
        b := get_byte(msg, pos);
        pos := pos + 1;
        v := v + (b & 127) * shift;
        shift := shift * 128;
        EXIT WHEN b < 128;
      END LOOP;
      IF wire_type = 0 THEN
        num := v;
      ELSE
        bytes := substring(msg FROM pos + 1 FOR v::int);
        pos := pos + v::int;
      END IF;
    ELSIF wire_type IN (1, 5) THEN
      bytes := substring(msg FROM pos + 1 FOR CASE wire_type WHEN 1 THEN 8 ELSE 4 END);
      pos := pos + length(bytes);
    ELSE
      RAISE EXCEPTION 'Unexpected wire type % in %', wire_type, msg;
    END IF;
    RETURN NEXT;
  END LOOP;
END $$;

-- The type OID and the serialized QLValuePB of a column of an image. Both NULL if the image does
-- not have the column, and the value NULL if the column is NULL.
CREATE FUNCTION cdc_image_column(image bytea, attnum int, OUT type_oid oid, OUT value bytea)
LANGUAGE sql IMMUTABLE STRICT AS $$
  SELECT (SELECT num FROM pb_fields(c.bytes) WHERE field = 2)::bigint::oid,
         (SELECT bytes FROM pb_fields(c.bytes) WHERE field = 3)
  FROM pb_fields(image) c
  WHERE c.field = 1 AND (SELECT num FROM pb_fields(c.bytes) WHERE field = 1) = attnum
$$;

-- QLValuePB::int32_value, a varint that is 64 bits wide when negative.
CREATE FUNCTION cdc_image_int32(image bytea, attnum int) RETURNS int
LANGUAGE sql IMMUTABLE STRICT AS $$
  SELECT (CASE WHEN num >= 2::numeric ^ 63 THEN num - 2::numeric ^ 64 ELSE num END)::int
  FROM pb_fields((cdc_image_column(image, attnum)).value) WHERE field = 3
$$;

-- QLValuePB::string_value.
CREATE FUNCTION cdc_image_text(image bytea, attnum int) RETURNS text
LANGUAGE sql IMMUTABLE STRICT AS $$
  SELECT convert_from(bytes, 'UTF8')
  FROM pb_fields((cdc_image_column(image, attnum)).value) WHERE field = 7
$$;
)#";

// SQL for the value of a column in a before or after image of the CDC table, as text, NULL if the
// column is NULL or the image does not have it.
inline std::string Int32Value(const std::string& image, int attnum) {
  return Format("cdc_image_int32($0, $1)::text", image, attnum);
}

inline std::string StringValue(const std::string& image, int attnum) {
  return Format("cdc_image_text($0, $1)", image, attnum);
}

// SQL for the type OID of a column in a before or after image of the CDC table.
inline std::string TypeOid(const std::string& image, int attnum) {
  return Format("(cdc_image_column($0, $1)).type_oid", image, attnum);
}

// The images of the CDC table that a query returns as hex, as text.
inline Result<std::string> ImagesAsText(pgwrapper::PGConn& conn, const std::string& hex_query) {
  std::vector<std::string> images;
  for (const auto& hex : VERIFY_RESULT(conn.FetchRows<std::string>(hex_query))) {
    CdcTableImagePB image;
    SCHECK(image.ParseFromString(a2b_hex(hex)), Corruption, "Not a CdcTableImagePB: $0", hex);
    images.push_back(image.ShortDebugString());
  }
  return JoinStrings(images, "; ");
}

// Tests that the changes of the tables in the scope of a replication slot end up in the
// pg_yb_cdc_changes table of its database.
class CDCSDKCdcTableTest : public CDCSDKYsqlTest {
 public:
  void SetUp() override {
    CDCSDKYsqlTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_cdc_table) = true;
    // CDCSDKTestBase packs the row of an UPDATE that sets every non-key column, which the CDC
    // service otherwise reports as an insert without a before image.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_mark_update_packed_row) = true;
    // For slots that are bound to a publication.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) =
        true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_consumption) = true;
    // A walsender holds the lock of the slot that it streams, which is what says that a slot
    // streamed from the CDC table is active.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_exclusive_lock) = true;
    // The tests that split tablets do so themselves.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    // The master creates the CDC table through the postgres of some tserver, and only one
    // tserver of the mini cluster runs postgres. With the same auth key, every tserver can
    // connect to that one.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_auth_key) =
        RandomUniformInt<uint64_t>(1, std::numeric_limits<uint64_t>::max());
  }

  Status SetUpCluster(int num_masters = 1, bool colocated = false) {
    RETURN_NOT_OK(SetUpWithParams(
        3 /* replication_factor */, num_masters, colocated,
        false /* cdc_populate_safepoint_record */, true /* set_pgsql_proxy_bind_address */));
    RETURN_NOT_OK(WaitForYbSystemDatabase());
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    return conn.Execute(kImageFunctionsSql);
  }

  // Once the cluster is up, the master creates the yb_system database and the objects of
  // LISTEN/NOTIFY in it. Creating a database writes its whole catalog to the sys catalog tablet,
  // which the poller of that tablet takes long to get past, and the master is slow while it does.
  // A test that created its slot in the meantime would spend its time on that.
  Status WaitForYbSystemDatabase() {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          return VERIFY_RESULT(LeaderCatalogManager())
                     ->GetTableInfoFromNamespaceNameAndTableName(
                         YQL_DATABASE_PGSQL, master::kYbSystemDbName,
                         master::kPgYbNotificationsTableName, "public") != nullptr;
        },
        3 * kTimeout, "Wait for the yb_system database and its tables");
  }

  Result<master::CatalogManager*> LeaderCatalogManager() {
    return &VERIFY_RESULT(test_cluster()->GetLeaderMiniMaster())->catalog_manager_impl();
  }

  // Sets up the cluster, creates table t1 with the given number of tablets, a publication pub of
  // it and a slot of the publication. Returns a connection to the test database.
  Result<pgwrapper::PGConn> SetUpPublishedTable(int num_tablets = 3) {
    RETURN_NOT_OK(SetUpCluster());
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    RETURN_NOT_OK(CreateTestTable(conn, "t1", num_tablets));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    RETURN_NOT_OK(CreateSlot());
    return conn;
  }

  // Creates table (id int primary key, v text) with full before images.
  Status CreateTestTable(pgwrapper::PGConn& conn, const std::string& name, int num_tablets = 3) {
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (id INT PRIMARY KEY, v TEXT) SPLIT INTO $1 TABLETS", name, num_tablets));
    return conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY FULL", name);
  }

  // The filter on pg_yb_cdc_changes that selects the changes of the given table.
  Result<std::string> TableFilter(const std::string& table_name) {
    auto table = VERIFY_RESULT(GetTable(&test_cluster_, test_namespace_name, table_name));
    return Format("relfilenode = $0", VERIFY_RESULT(GetPgsqlTableOid(table.table_id())));
  }

  Result<int64_t> CountChanges(pgwrapper::PGConn& conn, const std::string& filter = "true") {
    return conn.FetchRow<int64_t>(
        Format("SELECT count(*) FROM $0 WHERE $1", master::kPgYbCdcChangesTableName, filter));
  }

  Status WaitForChanges(
      pgwrapper::PGConn& conn, int64_t expected, const std::string& filter = "true") {
    int64_t count = 0;
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          count = VERIFY_RESULT(CountChanges(conn, filter));
          return count >= expected;
        },
        kTimeout,
        Format("Wait for $0 changes matching [$1] in the CDC table", expected, filter));
  }

  Result<PgOid> DatabaseOid(pgwrapper::PGConn& conn) {
    return conn.FetchRow<pgwrapper::PGOid>(
        "SELECT oid FROM pg_database WHERE datname = current_database()");
  }

  // What the existing CDC tablet split tests set: cdc_state, the retention barriers and the
  // deletion of split tablets follow the pollers closely, so that a poller reading from a position
  // that has been released does not go unnoticed.
  void SetTabletSplitTestFlags() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_parent_tablet_deletion_task_retry_secs) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_split_tablets_interval_sec) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_aborted_intent_cleanup_ms) = 1000;
  }

  // The current tablets of the table, in partition order.
  Result<google::protobuf::RepeatedPtrField<master::TabletLocationsPB>> TabletLocations(
      const std::string& table_name) {
    auto table = VERIFY_RESULT(GetTable(&test_cluster_, test_namespace_name, table_name));
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
    return tablets;
  }

  Result<std::vector<TabletId>> TabletIds(const std::string& table_name) {
    std::vector<TabletId> result;
    for (const auto& tablet : VERIFY_RESULT(TabletLocations(table_name))) {
      result.push_back(tablet.tablet_id());
    }
    return result;
  }

  // Splits the tablet, after which the table has expected_num_tablets tablets.
  void SplitTablet(
      const std::string& table_name, const TabletId& tablet_id, int expected_num_tablets) {
    auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, table_name));
    // A tablet that came out of a split cannot be split before it has been compacted.
    ASSERT_OK(WaitForFlushTables(
        {table.table_id()}, /* add_indexes= */ false, /* timeout_secs= */ 30,
        /* is_compaction= */ false));
    ASSERT_OK(test_cluster_.mini_cluster_->CompactTablets());
    WaitUntilSplitIsSuccesful(tablet_id, table, expected_num_tablets);
  }

  // The tablets of user tables that have a CDC table poller, by the index of the tserver that runs
  // the poller.
  std::map<size_t, std::set<TabletId>> PolledTabletsByTserver() {
    std::map<size_t, std::set<TabletId>> result;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      if (!test_cluster()->mini_tablet_server(i)->is_started()) {
        continue;
      }
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        const auto& tablet_id = poller->GetProducerTabletInfo().tablet_id;
        if (tablet_id != master::kSysCatalogTabletId) {
          result[i].insert(tablet_id);
        }
      }
    }
    return result;
  }

  // The tablets of user tables that have a CDC table poller, on any tserver.
  std::set<TabletId> PolledTablets() {
    std::set<TabletId> result;
    for (const auto& [_, tablet_ids] : PolledTabletsByTserver()) {
      result.insert(tablet_ids.begin(), tablet_ids.end());
    }
    return result;
  }

  // The indexes of the tservers that run a poller of the tablet.
  std::vector<size_t> TserversPolling(const TabletId& tablet_id) {
    std::vector<size_t> result;
    for (const auto& [tserver, tablet_ids] : PolledTabletsByTserver()) {
      if (tablet_ids.contains(tablet_id)) {
        result.push_back(tserver);
      }
    }
    return result;
  }

  // Waits until the pollers are those of the current tablets of the table.
  Status WaitForPollersOfCurrentTablets(const std::string& table_name) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto tablet_ids = VERIFY_RESULT(TabletIds(table_name));
          return PolledTablets() == std::set<TabletId>(tablet_ids.begin(), tablet_ids.end());
        },
        kTimeout, Format("Wait for the pollers of the current tablets of $0", table_name));
  }

  // Stops the poller of the tablet from sending GetChanges, or lets it go on. A poller that is
  // only created later is stopped from the start.
  void PausePollerOf(const TabletId& tablet_id) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_tablet_filter) = tablet_id;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = -1;
    ASSERT_OK(WaitForIdlePollersOf({tablet_id}));
  }

  // Waits until no poller of the tablets, which are paused, has a GetChanges or an apply under way
  // from before it was paused. A paused poller sleeps between looking whether it still is.
  Status WaitForIdlePollersOf(const std::set<TabletId>& tablet_ids) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
            if (!test_cluster()->mini_tablet_server(i)->is_started()) {
              continue;
            }
            auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
            if (!consumer) {
              continue;
            }
            for (const auto& poller : consumer->TEST_ListPollers()) {
              if (tablet_ids.contains(poller->GetProducerTabletInfo().tablet_id) &&
                  !poller->TEST_Is_Sleeping()) {
                return false;
              }
            }
          }
          return true;
        },
        kTimeout, "Wait for the paused pollers to be idle");
  }

  void ResumePollers() { ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 0; }

  // The stream of the slot itself, which only its slot entry in cdc_state is of. Not what
  // pg_replication_slots.yb_stream_id shows, which is the internal stream.
  Result<xrepl::StreamId> StreamOfSlot(const std::string& slot_name) {
    auto& catalog_manager = *VERIFY_RESULT(LeaderCatalogManager());
    for (const auto& stream_id : catalog_manager.GetAllXReplStreamIds()) {
      auto stream = catalog_manager.GetXReplStreamInfo(stream_id);
      if (stream.ok() && (*stream)->GetCdcsdkYsqlReplicationSlotName().ToString() == slot_name) {
        return stream_id;
      }
    }
    return STATUS_FORMAT(NotFound, "No stream of slot $0", slot_name);
  }

  // Creates a replication slot. Its scope is the tables of the publication, or every table if no
  // publication is given. Returns the slot's stream.
  Result<xrepl::StreamId> CreateSlot(
      const std::string& publication_name = "pub", const std::string& slot_name = "test_slot_1") {
    if (publication_name.empty()) {
      RETURN_NOT_OK(CreateDBStreamWithReplicationSlot(slot_name));
    } else {
      RETURN_NOT_OK(CreateConsistentSnapshotStreamWithReplicationSlot(
          slot_name, CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT, false /* verify_snapshot_name */,
          test_namespace_name, "pgoutput", publication_name));
    }
    // Not the stream that these return, which is from pg_replication_slots.
    slot_id_ = VERIFY_RESULT(StreamOfSlot(slot_name));
    return slot_id_;
  }

  // Inserts rows until stopped, some on their own and some in transactions that span tablets. An
  // id is inserted once, so every row of the table is one change. While *paused is set, inserts
  // nothing.
  void StartInserts(
      TestThreadHolder* thread_holder, const std::string& table_name,
      const std::string& value_sql = "'a'", const std::atomic<bool>* paused = nullptr) {
    thread_holder->AddThreadFunctor(
        [this, table_name, value_sql, paused, &stop = thread_holder->stop_flag()] {
          auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
          for (int i = 0; !stop.load(std::memory_order_acquire); ++i) {
            if (paused && paused->load(std::memory_order_acquire)) {
              SleepFor(20ms);
              continue;
            }
            const int id = 4 * i + 1;
            // A split or a leader change can fail a statement. What matters is what got
            // committed.
            auto status =
                conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, $2)", table_name, id, value_sql);
            if (status.ok()) {
              status = conn.Execute("BEGIN");
            }
            if (status.ok()) {
              status = conn.ExecuteFormat(
                  "INSERT INTO $0 SELECT i, $3 FROM generate_series($1, $2) i", table_name,
                  id + 1, id + 3, value_sql);
            }
            if (status.ok()) {
              status = conn.Execute("COMMIT");
            }
            if (!status.ok()) {
              LOG(INFO) << "Inserts of iteration " << i << " failed: " << status;
              ASSERT_OK(conn.Execute("ROLLBACK"));
            }
            SleepFor(20ms);
          }
        });
  }

  // To be called once the inserts have stopped. Every row of the table arrives in the CDC table,
  // once.
  void VerifyInserts(pgwrapper::PGConn& conn, const std::string& table_name) {
    const auto num_rows =
        ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT count(*) FROM $0", table_name)));
    ASSERT_GT(num_rows, 0);
    ASSERT_OK(WaitForChanges(conn, num_rows));
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), num_rows);
    // The same rows, not just as many.
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
            "SELECT count(*) FROM $0 WHERE id NOT IN (SELECT ($1)::int FROM $2)", table_name,
            Int32Value("after", kIdAttnum), master::kPgYbCdcChangesTableName))),
        0);
  }

  // Tablets are split while rows are inserted, and with split_children two of their children
  // after them.
  void TestTabletSplits(bool split_children, const CdcTableScenarioHooks& hooks = {}) {
    SetTabletSplitTestFlags();
    auto conn = ASSERT_RESULT(SetUpPublishedTable());

    TestThreadHolder thread_holder;
    ASSERT_NO_FATALS(hooks.start(conn, &thread_holder));
    StartInserts(&thread_holder, "t1");
    ASSERT_OK(WaitForChanges(conn, 100));

    auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
    ASSERT_EQ(tablet_ids.size(), 3);
    SplitTablet("t1", tablet_ids[0], 4);
    SplitTablet("t1", tablet_ids[1], 5);
    if (split_children) {
      tablet_ids = ASSERT_RESULT(TabletIds("t1"));
      ASSERT_EQ(tablet_ids.size(), 5);
      SplitTablet("t1", tablet_ids[0], 6);
      SplitTablet("t1", tablet_ids[1], 7);
    }
    ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
    SleepFor(5s * kTimeMultiplier);

    thread_holder.Stop();
    ASSERT_NO_FATALS(hooks.verify ? hooks.verify(conn) : VerifyInserts(conn, "t1"));
  }

  // A tablet is split while its poller has changes left to read, which the pollers of its
  // children read: once the poller is told about the split, or, with restart_master, once a new
  // master leader has the children polled without having heard from that poller.
  void TestTabletSplitWithUnreadChanges(
      bool restart_master, const CdcTableScenarioHooks& hooks = {}) {
    SetTabletSplitTestFlags();
    auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
    const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
    ASSERT_EQ(tablet_ids.size(), 1);

    ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
    ASSERT_OK(WaitForChanges(conn, 20));
    TestThreadHolder thread_holder;
    ASSERT_NO_FATALS(hooks.start(conn, &thread_holder));

    // Written to the tablet, and not read from it before it is split.
    PausePollerOf(tablet_ids[0]);
    ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(21, 50) i"));
    const MicrosTime unread_changes_written = GetCurrentTimeMicros();
    SplitTablet("t1", tablet_ids[0], 2);
    ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(51, 80) i"));

    if (!restart_master) {
      // The split tablet is still the one polled.
      SleepFor(5s * kTimeMultiplier);
      ASSERT_EQ(PolledTablets(), std::set<TabletId>{tablet_ids[0]});
    }
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 20);
    ASSERT_NO_FATALS(hooks.poller_paused(conn, unread_changes_written));

    if (restart_master) {
      ASSERT_OK(test_cluster()->mini_master()->Restart());
      ASSERT_OK(test_cluster()->WaitForAllTabletServers());
      ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(81, 100) i"));
    } else {
      ResumePollers();
    }
    ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
    thread_holder.Stop();
    ASSERT_NO_FATALS(hooks.verify ? hooks.verify(conn) : VerifyInserts(conn, "t1"));
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), restart_master ? 100 : 80);
  }

  // Of the slot that CreateSlot made last.
  xrepl::StreamId slot_id_ = xrepl::StreamId::Nil();
};

}  // namespace yb::cdc
