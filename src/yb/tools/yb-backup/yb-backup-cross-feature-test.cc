// Copyright (c) YugabyteDB, Inc.
//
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

#include <gmock/gmock.h>

#include "yb/client/client-test-util.h"
#include "yb/client/table_info.h"
#include "yb/client/ql-dml-test-base.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/master/master_client.pb.h"

#include "yb/tools/yb-backup/yb-backup-test_base.h"

#include "yb/gutil/callback.h"
#include "yb/util/backoff_waiter.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_ddl_atomicity_test_base.h"

using namespace std::chrono_literals;
using namespace std::literals;

DECLARE_bool(ysql_yb_enable_replica_identity);
DECLARE_int32(TEST_partitioning_version);
DECLARE_int32(TEST_table_owned_vector_reverse_mapping);

namespace {

const auto kDefaultTimeout = 30s;

template <size_t N>
  std::string bytes_to_str(const char (&bytes)[N]) {
    // Correctly instantiates std::string if an array conains a zero char and handles the case with
    // null-terminated string ignoring the last element.
    return std::string(bytes, N - (bytes[N - 1] == '\0' ? 1 : 0));
  }

}  // anonymous namespace

namespace yb {
namespace tools {

class YBBackupTestNumTablets : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);

    // For convenience, rather than create a subclass for tablet splitting tests, add tablet split
    // flags here since they shouldn't really affect non-tablet splitting tests.
    options->extra_master_flags.push_back("--enable_automatic_tablet_splitting=false");
    options->extra_tserver_flags.push_back("--db_filter_block_size_bytes=2048");
    options->extra_tserver_flags.push_back("--db_index_block_size_bytes=2048");
    options->extra_tserver_flags.push_back("--db_block_size_bytes=1024");
    options->extra_tserver_flags.push_back("--ycql_num_tablets=3");
    options->extra_tserver_flags.push_back("--ysql_num_tablets=3");
    options->extra_tserver_flags.push_back("--cleanup_split_tablets_interval_sec=1");
  }

  string default_db_ = "yugabyte";
};

class YBBackupTestColocatedTablesWithTablespaces : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->replication_factor = 3;
  }
  void SetupTablespaces() {
    const std::string placement_info_1 = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack1",
            "min_num_replicas" : 1
          }
      ]
    }'
  )#";
    ASSERT_OK(cluster_->AddTabletServer(
        ExternalMiniClusterOptions::kDefaultStartCqlProxy,
        {"--placement_cloud=cloud1", "--placement_region=datacenter1", "--placement_zone=rack2"}));
    const std::string placement_info_2 = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack2",
            "min_num_replicas" : 1
          }
      ]
    }'
  )#";

    ASSERT_OK(cluster_->AddTabletServer(
        ExternalMiniClusterOptions::kDefaultStartCqlProxy,
        {"--placement_cloud=cloud1", "--placement_region=datacenter1", "--placement_zone=rack3"}));
    const std::string placement_info_3 = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack3",
            "min_num_replicas" : 1
          }
      ]
    }'
  )#";
    ASSERT_NO_FATALS(RunPsqlCommand(
        "CREATE TABLESPACE tsp1 WITH (replica_placement=" + placement_info_1 + ")",
        "CREATE TABLESPACE"));

    ASSERT_NO_FATALS(RunPsqlCommand(
        "CREATE TABLESPACE tsp2 WITH (replica_placement=" + placement_info_2 + ")",
        "CREATE TABLESPACE"));

    ASSERT_NO_FATALS(RunPsqlCommand(
        "CREATE TABLESPACE tsp3 WITH (replica_placement=" + placement_info_3 + ")",
        "CREATE TABLESPACE"));
  }

  void SetupColocatedGeoPartitionedTables(std::string backup_db_name) {
    SetupTablespaces();
    ASSERT_NO_FATALS(RunPsqlCommand(
        Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
    SetDbName(backup_db_name);

    ASSERT_NO_FATALS(CreateTable(
        "CREATE TABLE t1 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region)) PARTITION BY "
        "LIST (region)"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_1 PARTITION OF t1 FOR VALUES IN "
                    "('USWEST') TABLESPACE tsp1;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_2 PARTITION OF t1 FOR VALUES IN "
                    "('USEAST') TABLESPACE tsp2;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_3 PARTITION OF t1 FOR VALUES IN "
                    "('APSOUTH') TABLESPACE tsp3;"));
    ASSERT_NO_FATALS(CreateTable("CREATE TABLE t1_default PARTITION OF t1 DEFAULT;"));

    ASSERT_NO_FATALS(CreateTable(
        "CREATE TABLE t2 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region)) PARTITION BY "
        "LIST (region)"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_1 PARTITION OF t2 FOR VALUES IN "
                    "('USWEST') TABLESPACE tsp1;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_2 PARTITION OF t2 FOR VALUES IN "
                    "('USEAST') TABLESPACE tsp2;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_3 PARTITION OF t2 FOR VALUES IN "
                    "('APSOUTH') TABLESPACE tsp3;"));
    ASSERT_NO_FATALS(CreateTable("CREATE TABLE t2_default PARTITION OF t2 DEFAULT;"));

    std::vector<std::string> regions = {"USWEST", "USEAST", "APSOUTH", "EUWEST", "APSOUTHEAST"};
    for (int i = 0; i < 30; ++i) {
      ASSERT_NO_FATALS(
          InsertOneRow(Format("INSERT INTO t1 VALUES ($0, '$1', $2)", i, regions[i % 5], 100 * i)));
    }

    for (int i = 0; i < 30; ++i) {
      ASSERT_NO_FATALS(
          InsertOneRow(Format("INSERT INTO t2 VALUES ($0, '$1', $2)", i, regions[i % 5], 200 * i)));
    }
  }

  void SetupMixColocatedGeoPartitionedTables(std::string backup_db_name) {
    SetupTablespaces();
    ASSERT_NO_FATALS(RunPsqlCommand(
        Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
    SetDbName(backup_db_name);

    ASSERT_NO_FATALS(CreateTable(
        "CREATE TABLE t1 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region)) PARTITION BY "
        "LIST (region)"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_1 PARTITION OF t1 FOR VALUES IN "
                    "('USWEST') WITH (COLOCATION=FALSE) TABLESPACE tsp1;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_2 PARTITION OF t1 FOR VALUES IN "
                    "('USEAST') TABLESPACE tsp2;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_3 PARTITION OF t1 FOR VALUES IN "
                    "('APSOUTH') TABLESPACE tsp3;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t1_default PARTITION OF t1 DEFAULT WITH (COLOCATION=FALSE);"));

    ASSERT_NO_FATALS(CreateTable(
        "CREATE TABLE t2 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region)) PARTITION BY "
        "LIST (region)"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_1 PARTITION OF t2 FOR VALUES IN "
                    "('USWEST') WITH (COLOCATION=FALSE) TABLESPACE tsp1;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_2 PARTITION OF t2 FOR VALUES IN "
                    "('USEAST') WITH (COLOCATION=FALSE) TABLESPACE tsp2;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_3 PARTITION OF t2 FOR VALUES IN "
                    "('APSOUTH') WITH (COLOCATION=FALSE) TABLESPACE tsp3;"));
    ASSERT_NO_FATALS(
        CreateTable("CREATE TABLE t2_default PARTITION OF t2 DEFAULT WITH (COLOCATION=FALSE);"));

    std::vector<std::string> regions = {"USWEST", "USEAST", "APSOUTH", "EUWEST", "APSOUTHEAST"};
    for (int i = 0; i < 30; ++i) {
      ASSERT_NO_FATALS(
          InsertOneRow(Format("INSERT INTO t1 VALUES ($0, '$1', $2)", i, regions[i % 5], 100 * i)));
    }

    for (int i = 0; i < 30; ++i) {
      ASSERT_NO_FATALS(
          InsertOneRow(Format("INSERT INTO t2 VALUES ($0, '$1', $2)", i, regions[i % 5], 200 * i)));
    }
  }

  void SetKeepIndexTablespaceOnRebuild(bool value) {
    const auto value_str = value ? "true"s : "false"s;
    ASSERT_OK(cluster_->SetFlagOnTServers(
        "ysql_yb_keep_colocated_index_tablespace_on_rebuild", value_str));
    ASSERT_OK(WaitFor([this, value]() -> Result<bool> {
      for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
        auto conn = VERIFY_RESULT(cluster_->ConnectToDB("yugabyte", i));
        if (VERIFY_RESULT(conn.FetchRow<std::string>(
                "SHOW yb_keep_colocated_index_tablespace_on_rebuild")) != (value ? "on" : "off")) {
          return false;
        }
      }
      return true;
    }, 30s, "yb_keep_colocated_index_tablespace_on_rebuild reaches postgres"));
  }

  // Creates database db with table t and its index t_v in tablespace tsp1, plus a table in tsp1
  // if with_table_in_tsp1, then rewrites t, which rebuilds t_v.
  void SetupIndexInOwnTablespaceAndRewrite(const std::string& db, bool with_table_in_tsp1) {
    {
      auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
      ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", db));
    }
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db));
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT, w INT)"));
    ASSERT_OK(conn.Execute("CREATE INDEX t_v ON t (v) TABLESPACE tsp1"));
    if (with_table_in_tsp1) {
      ASSERT_OK(conn.Execute("CREATE TABLE t2 (k INT PRIMARY KEY) TABLESPACE tsp1"));
    }
    ASSERT_OK(conn.Execute("INSERT INTO t SELECT g, g, g FROM generate_series(1, 100) g"));
    ASSERT_OK(conn.Execute("ALTER TABLE t ALTER COLUMN w TYPE BIGINT"));
  }

  // The tablespace of the tablegroup that stores the index, then of the one in pg_depend.
  Result<std::string> IndexPlacement(pgwrapper::PGConn& conn, const std::string& index) {
    return conn.FetchRow<std::string>(Format(
        "SELECT coalesce(ts.spcname, g.grpname) || ' ' || coalesce(dts.spcname, dg.grpname) "
        "FROM pg_yb_tablegroup g LEFT JOIN pg_tablespace ts ON ts.oid = g.grptablespace, "
        "pg_depend d JOIN pg_yb_tablegroup dg ON dg.oid = d.refobjid "
        "LEFT JOIN pg_tablespace dts ON dts.oid = dg.grptablespace "
        "WHERE g.oid = (yb_table_properties('$0'::regclass)).tablegroup_oid "
        "AND d.classid = 'pg_class'::regclass AND d.objid = '$0'::regclass "
        "AND d.refclassid = 'pg_yb_tablegroup'::regclass", index));
  }

  void CheckIndexHasAllRows(pgwrapper::PGConn& conn, int64_t rows) {
    ASSERT_OK(conn.Fetch("SELECT yb_index_check('t_v'::regclass)"));
    ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
    const auto query = "SELECT count(*) FROM t WHERE v > 0"s;
    ASSERT_STR_CONTAINS(ASSERT_RESULT(conn.FetchAllAsString("EXPLAIN " + query)), "t_v");
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(query)), rows);
    ASSERT_OK(conn.Execute("RESET enable_seqscan"));
  }

  void BackupAndRestoreWithTablespaces(const std::string& db, const std::string& restore_db) {
    const auto backup_dir = GetTempDir("backup_" + db);
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", "ysql." + db,
         "create"}));
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace",
         "ysql." + restore_db, "restore"}));
  }

  void CreateTablespaceTsp1() {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(conn.Execute(
        "CREATE TABLESPACE tsp1 WITH (replica_placement='{\"num_replicas\": 1, "
        "\"placement_blocks\": [{\"cloud\": \"cloud1\", \"region\": \"datacenter1\", "
        "\"zone\": \"rack1\", \"min_num_replicas\": 1}]}')"));
  }
};
// Test backup/restore on table with UNIQUE constraint when default number of tablets differs. When
// creating the table, the default is 3; when restoring, the default is 2. Restore should restore
// the unique constraint index as 3 tablets since the tablet snapshot files are already split into 3
// tablets.
//
// For debugging, run ./yb_build.sh with extra flags:
// - --extra-daemon-flags "--vmodule=client=1,table_creator=1"
// - --test-args "--verbose_yb_backup"
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLChangeDefaultNumTablets),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";
  const string index_name = table_name + "_v_key";

  ASSERT_NO_FATALS(CreateTable(Format(
      "CREATE TABLE $0 (k INT PRIMARY KEY, v TEXT, UNIQUE (v))", table_name)));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 3);

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // When restore runs the CREATE TABLE, make it run in an environment where the default number of
  // tablets is different. Namely, run it with new default 2 (previously 3). This won't affect the
  // table since the table is generated with SPLIT clause specifying 3, but it will change the way
  // the unique index is created because the unique index has no corresponding grammar to specify
  // number of splits in ysql_dump file.
  for (auto ts : cluster_->tserver_daemons()) {
    ts->Shutdown();
    ts->mutable_flags()->push_back("--ysql_num_tablets=2");
    ASSERT_OK(ts->Restart());
  }

  // Check that --ysql_num_tablets=2 is working as intended by
  // 1. running the CREATE TABLE that is expected to be found in the ysql_dump file and
  // 2. finding 2 index tablets
  ASSERT_NO_FATALS(RunPsqlCommand(Format("DROP TABLE $0", table_name), "DROP TABLE"));
  ASSERT_NO_FATALS(CreateTable(Format(
      "CREATE TABLE $0 (k INT PRIMARY KEY, v TEXT, UNIQUE (v))", table_name)));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 2);

  // Restore should notice that the index it creates from ysql_dump file (2 tablets) differs from
  // the external snapshot (3 tablets), so it should adjust to match the snapshot (3 tablets).
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 3);

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test delete_snapshot operation, where one of the tablets involved in the delete snapshot
// operation is already deleted (For example: due to tablet splitting).
// 1. create a table with 3 pre-split tablets.
// 2. create a database snapshot
// 3. split one of the tablets to make 4 tablets
// 4. delete the snapshot created at 2
TEST_F(YBBackupTest, DeleteSnapshotAfterTabletSplitting) {
  const string table_name = "mytbl";
  const string default_db = "yugabyte";
  LOG(INFO) << Format("Create table '$0'", table_name);
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v INT)", table_name)));
  LOG(INFO) << "Insert values";
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 (k,v) SELECT i,i FROM generate_series(1,10000) AS i", table_name),
      10000));
  // Verify tablets count and get table_id
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  constexpr int middle_index = 1;
  TableId table_id = tablets[0].table_id();
  LOG(INFO) << "Create snapshot";
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_id));
  LOG(INFO) << "Split one tablet Manually and wait for parent tablet to be deleted.";
  string tablet_id = tablets[middle_index].tablet_id();
  // Split it && Wait for split to complete.
  constexpr int num_tablets = 4;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db, table_name, /* wait_for_parent_deletion */ true, tablet_id));
  LOG(INFO) << "Finish tablet splitting";
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  // Delete the snapshot after the parent tablet has been deleted
  LOG(INFO) << "Delete snapshot";
  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));
  // Make sure the snapshot has been deleted
  LOG(INFO) << "Wait snapshot to be Deleted";
  ASSERT_OK(snapshot_util_->WaitAllSnapshotsDeleted());
}

// Test fixture class for tests that need multiple masters (ex: master failover scenarios)
class YBBackupTestMultipleMasters : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->num_masters = 3;
  }
};

// Test delete_snapshot operation completes successfully when one of the tablets involved in the
// delete snapshot operation is already deleted (For example: due to tablet splitting) and a master
// failover happens after that.
// 1. create a table with 3 pre-split tablets.
// 2. create a database snapshot
// 3. split one of the tablets to make 4 tablets and wait for the parent tablet to be deleted
// 4. perform a master leader failover - the new master will not have any state for this deleted
// parent tablet
// 5. delete the snapshot created at 2
TEST_F_EX(
    YBBackupTest, DeleteSnapshotAfterTabletSplittingAndMasterFailover,
    YBBackupTestMultipleMasters) {
  const string table_name = "mytbl";
  const string default_db = "yugabyte";
  LOG(INFO) << Format("Create table '$0'", table_name);
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v INT)", table_name)));
  LOG(INFO) << "Insert values";
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 (k,v) SELECT i,i FROM generate_series(1,1000) AS i", table_name),
      1000));
  // Verify tablets count and get table_id
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  TableId table_id = tablets[0].table_id();
  LOG(INFO) << "Create snapshot";
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_id));
  LOG(INFO) << "Split one tablet Manually and wait for parent tablet to be deleted.";
  constexpr int middle_index = 1;
  string tablet_id = tablets[middle_index].tablet_id();
  // Split it && Wait for split to complete.
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db, table_name, /* wait_for_parent_deletion */ true, tablet_id));
  LOG(INFO) << "Finish tablet splitting";
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db, table_name));
  LogTabletsInfo(tablets);
  constexpr int num_tablets = 4;
  ASSERT_EQ(tablets.size(), num_tablets);
  // Perform a master failover. the new master will not have any state for this deleted parent
  // tablet.
  LOG(INFO) << "Fail over the master leader";
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  // Delete the snapshot after the parent tablet has been deleted
  LOG(INFO) << "Delete snapshot";
  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));
  // Make sure the snapshot has been deleted
  LOG(INFO) << "Wait snapshot to be Deleted";
  ASSERT_OK(snapshot_util_->WaitAllSnapshotsDeleted());
}

// WARNING: The following test currently does not test what it describes below (different boundaries
// but the same number of partitions), but rather both a different number of partitions and
// different boundaries, which tests a simpler and different path of the code.  #23303 is the GitHub
// issue to fix this.  It has more information, but also see the comments prefixed with MLILLIBRIDGE
// below.
//
// Test backup/restore when a hash-partitioned table undergoes manual tablet splitting.  Most
// often, if tablets are split after creation, the partition boundaries will not be evenly spaced.
// This then differs from the boundaries of a hash table that is pre-split with the same number of
// tablets.  Restoring snapshots to a table with differing partition boundaries should be detected
// and handled by repartitioning the table, even if the number of partitions are equal.  This test
// exercises that:
// 1. start with 3 pre-split tablets
// 2. split one of them to make 4 tablets
// 3. backup
// 4. restore, which will initially create [sic] 4 pre-split tablets then realize the partition
//    boundaries differ
TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLManualTabletSplit),
    YBBackupTestNumTablets) {
  const string table_name = "mytbl";

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY)", table_name)));

  // Insert rows that hash to each possible partition range for both manual split and even split.
  //
  // part range    | k  | hash   | manual split part num | even split part num | interesting
  //       -0x3fff | 1  | 0x1210 | 1                     | 1                   | N
  // 0x3fff-0x5555 | 6  | 0x4e58 | 1                     | 2                   | Y
  // 0x5555-0x7ffe | 9  | 0x5d60 | 2                     | 2                   | N
  // 0x7ffe-0xa6e8 | 23 | 0x986c | 2                     | 3                   | Y
  // 0xa6e8-0xaaaa | 4  | 0x9eaf | 3                     | 3                   | N
  // 0xaaaa-0xbffd | 27 | 0xbd51 | 4                     | 3                   | Y
  // 0xbffd-       | 2  | 0xc0c4 | 4                     | 4                   | N
  //
  // Split ranges are further discused in comments below.
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (generate_series(1, 100))", table_name), 100));
  string select_query = Format("SELECT k, to_hex(yb_hash_code(k)) AS hash FROM $0"
                               " WHERE k IN (1, 2, 4, 6, 9, 23, 27) ORDER BY hash",
                               table_name);
  string select_output = R"#(
                            k  | hash
                           ----+------
                             1 | 1210
                             6 | 4e58
                             9 | 5d60
                            23 | 986c
                             4 | 9eaf
                            27 | bd51
                             2 | c0c4
                           (7 rows)
                         )#";
  ASSERT_NO_FATALS(RunPsqlCommand(select_query, select_output));

  // It has three tablets because of --ysql_num_tablets=3.
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  const std::vector<std::string> initial_split_points = {"\x55\x55", "\xaa\xaa"};
  ASSERT_EQ(ASSERT_RESULT(GetSplitPoints(tablets)), initial_split_points);

  // Choose the middle tablet among
  // -       -0x5555
  // - 0x5555-0xaaaa
  // - 0xaaaa-
  constexpr int middle_index = 1;
  ASSERT_EQ(tablets[middle_index].partition().partition_key_start(), "\x55\x55");
  string tablet_id = tablets[middle_index].tablet_id();

  // Flush table because it is necessary for manual tablet split.
  auto table_id = ASSERT_RESULT(GetTableId(table_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({table_id}));

  // Split it && Wait for split to complete.
  constexpr int num_tablets = 4;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, table_name, /* wait_for_parent_deletion */ false, tablet_id));

  // Verify that it has these four tablets:
  // -       -0x5555
  // - 0x5555-?
  // - ?-0xaaaa
  // - 0xaaaa-
  // Tablet splitting should choose the split point based on the existing data. Don't verify that
  // it chose the right split point: that is out of scope of this test. Just trust what it chose.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto three_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(three_split_points[0], initial_split_points[0]);
  ASSERT_EQ(three_split_points[2], initial_split_points[1]);


  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // On restore, running the ysql_dump file recreates the table.  ysql_dump
  // should specify SPLIT INTO 4 TABLETS because the table in snapshot has 4 tablets.
  // MLILLIBRIDGE: This is not true; the actual split is into 3 tablets.

  // Before performing restore, demonstrate that the table that would be created by the ysql_dump
  // file will have different splits.
  // MLILLIBRIDGE: Given the above misunderstanding, this does not demonstrate that.
  ASSERT_NO_FATALS(RunPsqlCommand(Format("DROP TABLE $0", table_name), "DROP TABLE"));
  ASSERT_NO_FATALS(CreateTable(
      Format("CREATE TABLE $0 (k INT PRIMARY KEY) SPLIT INTO 4 TABLETS", table_name)));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), 4);
  auto default_table_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_NE(three_split_points, default_table_split_points);

  // Restore should notice that the table it creates from ysql_dump file has different partition
  // boundaries from the one in the external snapshot EVEN THOUGH the number of partitions is four
  // in both, so it should recreate partitions to match the splits in the snapshot.
  // MLILLIBRIDGE: The number of partitions is not 4 in both.
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), 4);
  auto post_restore_splits = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(post_restore_splits, three_split_points);
  ASSERT_NO_FATALS(RunPsqlCommand(select_query, select_output));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore of a range-partitioned table
// without tablet splitting happening.
// Note: make sure there is no CatalogManager::RepartitionTable's log.
// This indicates the success of backup/restore of range-partitioned tables
// without the help RepartitionTable.
// This test exercises that:
// 1. start with a table with 3 pre-split tablets
// 2. insert data
// 3. backup
// 4. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestPreSplitYSQLRangeSplitTable),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";

  // Create table
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v TEXT, PRIMARY KEY(k ASC, v ASC))"
                                      " SPLIT AT VALUES ((10, 'f'), (20, 'n'))", table_name)));

  // Verify table has 3 tablets
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  // 'H' represents the KeyEntryType for Int32.
  // \x80\x00\x00\x0a = 0x80000000 ^ 10
  // \x80\x00\x00\x14 = 0x80000000 ^ 20
  // 'S' represents the KeyEntryType for String.
  // "f" and "n" are the split point values of column v
  // two '\x00' terminate a string value.
  // '!' indicates the end of the range group of a key.
  ASSERT_TRUE(CheckPartitions(tablets, {"H\x80\x00\x00\x0aSf\x00\x00!"s,
                                        "H\x80\x00\x00\x14Sn\x00\x00!"s}));

  // Insert data
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (1,'a'), (11,'h'), (21,'o')", table_name), 3));
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k  | v
        ----+---
          1 | a
         11 | h
         21 | o
        (3 rows)
      )#"
  ));

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), 3);
  ASSERT_TRUE(CheckPartitions(tablets, {"H\x80\x00\x00\x0aSf\x00\x00!"s,
                                        "H\x80\x00\x00\x14Sn\x00\x00!"s}));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k  | v
        ----+---
          1 | a
         11 | h
         21 | o
        (3 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore of a range-partitioned table with a range-partitioned index
// without tablet splitting happening.
// Note: make sure there is no CatalogManager::RepartitionTable's log.
// This indicates the success of backup/restore of range-partitioned tables
// without the help RepartitionTable.
// This test exercises that:
// 1. start with a table with 3 pre-split tablets
// 2. create an index with 3 pre-split tablets
// 3. insert data
// 4. backup
// 5. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestPreSplitYSQLRangeSplitTableAndIndex),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";
  const string index_name = "myidx";

  // Create table and index
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v TEXT, PRIMARY KEY(k ASC))"
                                      " SPLIT AT VALUES ((10), (20))", table_name)));
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX $0 ON $1 (v ASC)"
                                      " SPLIT AT VALUES (('f'), ('n'))", index_name, table_name)));

  // Verify both table and index have 3 tablets
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  // 'H' represents the KeyEntryType for Int32.
  // \x80\x00\x00\x0a = 0x80000000 ^ 10
  // \x80\x00\x00\x14 = 0x80000000 ^ 20
  // '!' indicates the end of the range group of a key.
  ASSERT_TRUE(CheckPartitions(tablets, {"H\x80\x00\x00\x0a!"s,
                                        "H\x80\x00\x00\x14!"s}));

  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);
  // 'S' represents the KeyEntryType for String.
  // "f" and "n" are the split point values.
  // one '\0' is the default split point value of an index's hidden column.
  // two '\0' terminate a string value.
  // '!' indicates the end of the range group of a key.
  ASSERT_TRUE(CheckPartitions(tablets, {"Sf\0\0\0!"s, "Sn\0\0\0!"s}));

  // Insert data
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (1,'a'), (11,'h'), (21,'o')", table_name), 3));
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k  | v
        ----+---
          1 | a
         11 | h
         21 | o
        (3 rows)
      )#"
  ));

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), 3);
  ASSERT_TRUE(CheckPartitions(tablets, {"H\x80\x00\x00\x0a!"s,
                                        "H\x80\x00\x00\x14!"s}));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 3);
  ASSERT_TRUE(CheckPartitions(tablets, {"Sf\0\0\0!"s, "Sn\0\0\0!"s}));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k  | v
        ----+---
          1 | a
         11 | h
         21 | o
        (3 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore when a range-partitioned table undergoes automatic tablet splitting.
// Note: after #12631 is fixed, make sure there is no CatalogManager::RepartitionTable's log.
// This indicates the success of backup/restore of range-partitioned tables
// without the help RepartitionTable.
// This test exercises that:
// 1. start with a table with 2 pre-split tablets
// 2. insert data into the table to trigger automatic tablet splitting
// 3. backup
// 4. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLAutomaticTabletSplitRangeTable),
          YBBackupTestNumTablets) {
  constexpr int expected_num_tablets = 4;
  // Lowered from the 128 MB default so these tiny tablets can split at all. Large enough that
  // GetMiddleKey finds a clean split point, small enough that the starting tablets exceed it.
  constexpr int kSplitThresholdBytes = 30000;
  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_size_threshold_bytes",
                                       IntToString(kSplitThresholdBytes)));
  // Enable automatic tablet splitting (overriden by YBBackupTestNumTablets).
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_automatic_tablet_splitting", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_limit_per_table",
                                       IntToString(expected_num_tablets)));
  // Setting low phase shards count per node explicitly to guarantee a table can split at least
  // up to expected_num_tablets per table within the low phase.
  const auto low_phase_shard_count_per_node = std::ceil(
      static_cast<double>(expected_num_tablets) / GetNumTabletServers());
  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_shard_count_per_node",
                                       IntToString(low_phase_shard_count_per_node)));
  // Splitting sizes a tablet by its leader's on-disk SST files. A load balancer leader move can
  // hand leadership to a replica that was still catching up during the flush below and so flushed
  // nothing: its data stays in an unflushed memtable, the tablet reports no SST bytes and, with no
  // further writes to trigger a flush, never becomes a split candidate.
  ASSERT_OK(cluster_->SetFlagOnMasters("load_balancer_max_concurrent_moves", "0"));

  const string table_name = "mytbl";

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k TEXT, PRIMARY KEY(k ASC))"
                                      " SPLIT AT VALUES (('5.'))", table_name)));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);

  // 'S' represents the KeyEntryType for String.
  // "5." is the split point value.
  // two '\0' terminate a string value.
  // '!' indicates the end of the range group of a key.
  ASSERT_TRUE(CheckPartitions(tablets, {"S5.\0\0!"s}));

  // Data is inserted on both sides of "5." so each starting tablet is split on its own. 1000..4999
  // sort before "5.", and 5000..8999 after it (since '0' > '.').
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT i::text FROM generate_series(1000, 8999) i", table_name),
      8000));

  // The table is flushed first, otherwise the tablet's real on-disk size isn't visible to the
  // split logic.
  auto table_id = ASSERT_RESULT(GetTableId(table_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({table_id}));

  // Wait until splitting settles and at least expected_num_tablets exist before taking the backup.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        if (!VERIFY_RESULT(test_admin_client_->IsTabletSplittingComplete(
                /* wait_for_parent_deletion = */ true))) {
          return false;
        }
        auto res = VERIFY_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
        return res.size() >= expected_num_tablets;
      }, 90s * kTimeMultiplier, Format("Waiting for tablet count: $0", expected_num_tablets)));

  // Capture the actual tablet count reached so the post-restore check compares against it rather
  // than a fixed number, verifying the partitioning is preserved regardless of the exact count.
  auto tablets_before_backup =
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  const auto num_tablets_before_backup = tablets_before_backup.size();
  ASSERT_GE(num_tablets_before_backup, expected_num_tablets);

  // Backup.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore.
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate number of tablets after restore.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), num_tablets_before_backup);

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore when a range-partitioned table undergoes manual tablet splitting.
// Note: after #12631 is fixed, make sure there is no CatalogManager::RepartitionTable's log.
// This indicates the success of backup/restore of range-partitioned tables
// without the help of RepartitionTable.
// This test exercises that:
// 1. start with 2 pre-split tablets
// 2. split one of them (3 tablets)
// 3. further split one of newly created tablets (4 tablets)
// 4. backup
// 5. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLManualTabletSplitRangeTable),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";

  // Create table
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k TEXT, PRIMARY KEY(k ASC))"
                                      " SPLIT AT VALUES (('4a'))", table_name)));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);

  // 'S' represents the KeyEntryType for String.
  // "4a" is the split point value.
  // two '\0' terminate a string value.
  // '!' indicates the end of the range group of a key.
  const std::string initial_split_point = "S4a\0\0!"s;
  ASSERT_TRUE(CheckPartitions(tablets, {initial_split_point}));

  // Insert data
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT i||'a' FROM generate_series(101, 150) i", table_name), 50));

  // Flush table
  auto table_id = ASSERT_RESULT(GetTableId(table_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({table_id}));

  // Split at split depth 0
  // Choose the first tablet among tablets: "" --- "4a" and "4a" --- ""
  int split_index = 0;
  ASSERT_EQ(tablets[split_index].partition().partition_key_start(), "");
  ASSERT_EQ(tablets[split_index].partition().partition_key_end(), initial_split_point);
  string tablet_id = tablets[split_index].tablet_id();

  // Split it && Wait for split to complete.
  int num_tablets = 3;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, table_name, /* wait_for_parent_deletion */ true, tablet_id));

  // Verify that it has these three tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto two_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(two_split_points[1], initial_split_point);

  // Further split at split depth 1
  split_index = 0;
  tablet_id = tablets[split_index].tablet_id();

  // Split it && wait for split to complete.
  num_tablets = 4;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, table_name, /* wait_for_parent_deletion */ false, tablet_id));

  // Verify that it has these four tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto three_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  // Verify the 3 split points contain as suffix the earlier 2 split points.
  ASSERT_TRUE(std::equal(three_split_points.begin() + 1,
                         three_split_points.end(),
                         two_split_points.begin(),
                         two_split_points.end()));

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  ASSERT_EQ(tablets.size(), 4);
  auto post_restore_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(post_restore_split_points,
            three_split_points);
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore when a range-partitioned unique index undergoes manual tablet splitting
// on its hidden column: ybuniqueidxkeysuffix.
// This test exercises that:
// 1. create a table and a unique index
// 2. insert data into the table
// 3. split the index on its hidden column into 3 tablets
// 4. backup
// 5. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLTabletSplitRangeUniqueIndexOnHiddenColumn),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";
  const string index_name = "myidx";

  // Create table and index
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table_name)));
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE UNIQUE INDEX $0 ON $1 (v ASC)",
                                      index_name, table_name)));

  // Verify the index has only one tablet
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);
  // Use this function for side effects. It validates the begin and end partitions are empty.
  ASSERT_RESULT(GetSplitPoints(tablets));

  // Insert data
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT *, null FROM generate_series(1, 100)", table_name), 100));

  // Flush index
  auto index_id = ASSERT_RESULT(GetTableId(index_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({index_id}));

  // Split the unique index into three tablets on its hidden column:
  // tablet-1 boundaries: [ "", (null, <ybctid-1>) )
  // tablet-2 boundaries: [ (null, <ybctid-1>), (null, <ybctid-2>) )
  // tablet-3 boundaries: [ (null, <ybctid-2>), "" )
  // Split at split depth 0
  int split_index = 0;
  ASSERT_EQ(tablets[split_index].partition().partition_key_start(), "");
  ASSERT_EQ(tablets[split_index].partition().partition_key_end(), "");
  string tablet_id = tablets[split_index].tablet_id();

  // Split it && Wait for split to complete.
  int num_tablets = 2;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, index_name, /* wait_for_parent_deletion */ true, tablet_id));


  // Verify that it has these two tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto one_split_point = ASSERT_RESULT(GetSplitPoints(tablets));

  // Further split at split depth 1
  split_index = 0;
  tablet_id = tablets[split_index].tablet_id();

  // Split it && Wait for split to complete.
  num_tablets = 3;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, index_name, /* wait_for_parent_deletion */ true, tablet_id));

  // Verify that it has these three tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto two_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(two_split_points[1], one_split_point[0]);

  // Verify yb_get_range_split_clause returns an empty string because null values are present
  // in split points.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT yb_get_range_split_clause('$0'::regclass)", index_name),
      R"#(
         yb_get_range_split_clause
        ---------------------------

        (1 row)
      )#"
  ));

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 3);
  auto post_restore_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(post_restore_split_points, two_split_points);

  // Verify yb_get_range_split_clause returns an empty string because null values are present
  // in split points.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT yb_get_range_split_clause('$0'::regclass)", index_name),
      R"#(
         yb_get_range_split_clause
        ---------------------------

        (1 row)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore when a range-partitioned regular index undergoes manual tablet splitting
// on its hidden column: ybidxbasectid.
// This test exercises that:
// 1. create a table and a regular index
// 2. insert data into the table
// 3. split the index on its hidden column into 3 tablets
// 4. backup
// 5. restore
TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLTabletSplitRangeIndexOnHiddenColumn),
    YBBackupTestNumTablets) {
  const string table_name = "mytbl";
  const string index_name = "myidx";

  // Create table and index
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table_name)));
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX $0 ON $1 (v ASC)", index_name, table_name)));

  // Verify the index has only one tablet
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);
  // Use this function for side effects. It validates the begin and end partitions are empty.
  ASSERT_RESULT(GetSplitPoints(tablets));

  // Insert data
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT *, 200 FROM generate_series(1, 100)", table_name), 100));

  // Flush index
  auto index_id = ASSERT_RESULT(GetTableId(index_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({index_id}));

  // Split the index into three tablets on its hidden column:
  // tablet-1 boundaries: [ "", (200, <ybctid-1>) )
  // tablet-2 boundaries: [ (200, <ybctid-1>), (200, <ybctid-2>) )
  // tablet-3 boundaries: [ (200, <ybctid-2>), "" )
  // Split at split depth 0
  int split_index = 0;
  ASSERT_EQ(tablets[split_index].partition().partition_key_start(), "");
  ASSERT_EQ(tablets[split_index].partition().partition_key_end(), "");
  string tablet_id = tablets[split_index].tablet_id();

  // Split it && Wait for split to complete.
  int num_tablets = 2;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, index_name, /* wait_for_parent_deletion */ true, tablet_id));

  // Verify that it has these two tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto one_split_point = ASSERT_RESULT(GetSplitPoints(tablets));

  // Further split at split depth 1
  split_index = 0;
  tablet_id = tablets[split_index].tablet_id();

  // Split it && Wait for split to complete.
  num_tablets = 3;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, index_name, /* wait_for_parent_deletion */ false, tablet_id));

  // Verify that it has these three tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);
  auto two_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(two_split_points[1], one_split_point[0]);

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 3);
  auto post_restore_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(two_split_points,
            post_restore_split_points);

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore when a range-partitioned GIN index undergoes manual tablet splitting and
// GinNullItem become part of its tablets' partition bounds.
// Any kind of GinNull (GinNullKey, GinEmptyItem, and GinNullItem) can be used for this test.
// In the case where GinNull is part of one partition bound of a GIN index, during backup,
// yb_get_range_split_clause fails to decode the partition bound, and YSQL_DUMP doesn't dump the
// SPLIT AT clause of the index.
// During restore, restoring snapshot to the index with different partition boundaries
// should be detected and handled by repartitioning the index. See CatalogManager::RepartitionTable.
// This test exercises that:
// 1. create a table and a GIN index
// 2. insert NULL data into the table
// 3. split the GIN index into 2 tablets to make GinNull become part of partition bounds
// 4. backup
// 5. restore
TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLTabletSplitGINIndexWithGinNullInPartitionBounds),
          YBBackupTestNumTablets) {
  const string table_name = "mytbl";
  const string index_name = "my_gin_idx";

  // Create table and index
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (v tsvector)", table_name)));
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX $0 ON $1 USING ybgin(v)",
                                      index_name, table_name)));

  // Verify the index has only one tablet
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);
  // Use this function for side effects. It validates the begin and end partitions are empty.
  ASSERT_OK(GetSplitPoints(tablets));

  // Insert data
  const string insert_null_sql = Format(R"#(
    DO $$$$
    BEGIN
      FOR i in 1..1000 LOOP
        INSERT INTO $0 VALUES (NULL);
      END LOOP;
    END $$$$;
  )#", table_name);
  ASSERT_NO_FATALS(RunPsqlCommand(insert_null_sql, "DO"));

  // Flush index
  auto index_id = ASSERT_RESULT(GetTableId(index_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({index_id}));

  // Split the GIN index into two tablets and wait for its split to complete.
  // The splits make GinNull become part of its tablets' partition bounds:
  // tablet-1 boundaries: [ "", (GinNullItem, <ybctid>) )
  // tablet-2 boundaries: [ (GinNullItem, <ybctid>), "" )
  const auto num_tablets = 2;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, index_name, /* wait_for_parent_deletion */ true, tablets[0].tablet_id()));

  // Verify that it has two tablets:
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), num_tablets);

  // Verify GinNull is in the split point.
  // 'v' represents the KeyEntryType for kGinNull.
  auto split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  ASSERT_EQ(split_points.size(), num_tablets - 1);
  ASSERT_EQ(split_points[0][0], 'v');

  // Backup
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Validate
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, index_name));
  ASSERT_EQ(tablets.size(), 2);
  auto post_restore_split_points = ASSERT_RESULT(GetSplitPoints(tablets));
  // Rely on CatalogManager::RepartitionTable to repartition the GIN index with correct partition
  // boundaries. Validate if repartition works correctly.
  ASSERT_EQ(split_points,
            post_restore_split_points);

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Test backup/restore on a colocated database which has colocated tables with tablespaces.
// Backup/Restore on such a database performed with --use_tablespaces option specified, will restore
// the tables to the corresponding tablespaces.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupColocatedTablesWithTablespaces)) {
  const string& backup_db_name = "backup_db";
  const string& restore_db_name = "restore_db";

  const std::string placement_info_1 = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack1",
            "min_num_replicas" : 1
          }
      ]
    }'
  )#";

  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE TABLESPACE tsp1 WITH (replica_placement=" + placement_info_1 + ")",
      "CREATE TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
  SetDbName(backup_db_name);

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t1 (a INT PRIMARY KEY) TABLESPACE tsp1"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t2 (a INT PRIMARY KEY)"));

  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO t1 VALUES ($0)", i)));
  }

  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO t2 VALUES ($0)", i)));
  }

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", backup_keyspace,
       "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", restore_keyspace,
       "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", "a\n---\n 0\n 1\n 2\n(3 rows)");
  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", "a\n---\n 0\n 1\n 2\n(3 rows)");
  RunPsqlCommand(" \\d t1",
  R"#(
                    Table "public.t1"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t1_pkey" PRIMARY KEY, lsm (a ASC), tablespace "tsp1", colocation: true
    Tablespace: "tsp1"
    Colocation: true
  )#");
  RunPsqlCommand(" \\d t2",
  R"#(
                    Table "public.t2"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t2_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
}

// A table rewrite keeps an index of a colocated table in the tablegroup of the index's own
// tablespace, and a backup with tablespaces restores it there with all its rows.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupColocatedIndexInOwnTablespaceAfterRewrite)) {
  ASSERT_NO_FATALS(CreateTablespaceTsp1());
  for (const bool with_table_in_tsp1 : {false, true}) {
    const auto db = Format("db_$0", with_table_in_tsp1);
    ASSERT_NO_FATALS(SetupIndexInOwnTablespaceAndRewrite(db, with_table_in_tsp1));
    {
      auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db));
      ASSERT_EQ(ASSERT_RESULT(IndexPlacement(conn, "t_v")), "tsp1 tsp1");
    }

    ASSERT_NO_FATALS(BackupAndRestoreWithTablespaces(db, db + "_restored"));
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db + "_restored"));
    ASSERT_EQ(ASSERT_RESULT(IndexPlacement(conn, "t_v")), "tsp1 tsp1");
    ASSERT_NO_FATALS(CheckIndexHasAllRows(conn, 100));
  }
}

// Before yb_keep_colocated_index_tablespace_on_rebuild, a table rewrite moved an index of a
// colocated table into its table's tablegroup. A backup with tablespaces taken after that must
// restore the index where its rows are.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupColocatedIndexMovedByRewrite)) {
  ASSERT_NO_FATALS(CreateTablespaceTsp1());
  ASSERT_NO_FATALS(SetKeepIndexTablespaceOnRebuild(false));
  for (const bool with_table_in_tsp1 : {false, true}) {
    const auto db = Format("db_$0", with_table_in_tsp1);
    ASSERT_NO_FATALS(SetupIndexInOwnTablespaceAndRewrite(db, with_table_in_tsp1));
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db));
    ASSERT_EQ(ASSERT_RESULT(IndexPlacement(conn, "t_v")), "default tsp1");
  }
  ASSERT_NO_FATALS(SetKeepIndexTablespaceOnRebuild(true));

  for (const bool with_table_in_tsp1 : {false, true}) {
    const auto db = Format("db_$0", with_table_in_tsp1);
    ASSERT_NO_FATALS(BackupAndRestoreWithTablespaces(db, db + "_restored"));
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db + "_restored"));
    ASSERT_EQ(ASSERT_RESULT(IndexPlacement(conn, "t_v")), "default default");
    ASSERT_NO_FATALS(CheckIndexHasAllRows(conn, 100));

    // The next rebuild keeps the index where it is.
    ASSERT_OK(conn.Execute("ALTER TABLE t ALTER COLUMN w TYPE INT"));
    ASSERT_EQ(ASSERT_RESULT(IndexPlacement(conn, "t_v")), "default default");
    ASSERT_NO_FATALS(CheckIndexHasAllRows(conn, 100));
  }
}

// Test backup/restore on a colocated database which has colocated tables with tablespaces.
// If Backup & Restore is performed on such a database without the --use-tablespaces flag then we
// restore the tables to the pg_default tablespace.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupColocatedTablesWithoutTablespaces)) {
  const string& backup_db_name = "backup_db";
  const string& restore_db_name = "restore_db";

  SetupTablespaces();

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
  SetDbName(backup_db_name);

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t1 (a INT PRIMARY KEY) TABLESPACE tsp1"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t2 (a INT PRIMARY KEY) TABLESPACE tsp2"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t3 (a INT PRIMARY KEY) TABLESPACE tsp3"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t4 (a INT PRIMARY KEY)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t5 (a INT PRIMARY KEY) TABLESPACE tsp1"));

  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO t1 VALUES ($0)", i)));
  }

  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO t2 VALUES ($0)", i)));
  }

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  // Backup without using the --use_tablespaces flag must succeed
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", backup_keyspace,
       "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", "a\n---\n 0\n 1\n 2\n(3 rows)");
  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", "a\n---\n 0\n 1\n 2\n(3 rows)");
  RunPsqlCommand(" \\d t1",
  R"#(
                    Table "public.t1"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t1_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
  RunPsqlCommand(" \\d t2",
  R"#(
                    Table "public.t2"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t2_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
  RunPsqlCommand(" \\d t3",
  R"#(
                    Table "public.t3"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t3_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
  RunPsqlCommand(" \\d t4",
  R"#(
                    Table "public.t4"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t4_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
  RunPsqlCommand(" \\d t5",
  R"#(
                    Table "public.t5"
     Column |  Type   | Collation | Nullable | Default
    --------+---------+-----------+----------+---------
     a      | integer |           | not null |
    Indexes:
        "t5_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
    Colocation: true
  )#");
  RunPsqlCommand(" \\dgrt",
  R"#(
                  List of tablegroup tables
          Group Name        | Group Owner | Name | Type  |  Owner
  --------------------------+-------------+------+-------+----------
   colocation_restore_16387 | postgres    | t1   | table | yugabyte
   colocation_restore_16387 | postgres    | t5   | table | yugabyte
   colocation_restore_16393 | postgres    | t2   | table | yugabyte
   colocation_restore_16399 | postgres    | t3   | table | yugabyte
   default                  | postgres    | t4   | table | yugabyte
  (5 rows)
  )#");
}

// Test backup/restore on a colocated database with tables having unique constraints.
// Verify that unique indexes are properly restored and contain the expected data.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupColocatedTablesWithUniqueConstraints)) {
  const string& backup_db_name = "backup_db_unique";
  const string& restore_db_name = "restore_db_unique";

  SetupTablespaces();

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
  SetDbName(backup_db_name);

  // Create tables with unique constraints in different tablespaces
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE t1 (a INT PRIMARY KEY, b INT UNIQUE, c TEXT) TABLESPACE tsp1"));
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE t2 (a INT PRIMARY KEY, b INT, c TEXT UNIQUE) TABLESPACE tsp2"));
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE t3 (a INT PRIMARY KEY, b INT, c TEXT, UNIQUE(b, c)) TABLESPACE tsp3"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t4 (a INT PRIMARY KEY, b INT UNIQUE, c TEXT)"));

  // Insert data into tables
  for (int i = 0; i < 5; ++i) {
    ASSERT_NO_FATALS(
        InsertOneRow(Format("INSERT INTO t1 VALUES ($0, $1, 'text$2')", i, i + 100, i)));
  }

  for (int i = 0; i < 5; ++i) {
    ASSERT_NO_FATALS(
        InsertOneRow(Format("INSERT INTO t2 VALUES ($0, $1, 'unique$2')", i, i + 200, i)));
  }

  for (int i = 0; i < 5; ++i) {
    ASSERT_NO_FATALS(
        InsertOneRow(Format("INSERT INTO t3 VALUES ($0, $1, 'combo$2')", i, i + 300, i)));
  }

  for (int i = 0; i < 5; ++i) {
    ASSERT_NO_FATALS(
        InsertOneRow(Format("INSERT INTO t4 VALUES ($0, $1, 'default$2')", i, i + 400, i)));
  }

  // Create table with partition and add a unique constraint.
  const std::string main_script = R"(
CREATE TABLE employees_hash(id text, name text, age int) PARTITION BY RANGE (age);
CREATE TABLE employees_hash_age_changes_25 PARTITION OF employees_hash FOR VALUES FROM (0) TO (25);
INSERT INTO employees_hash(id, name, age) VALUES (1, 'Hermione', 15);
ALTER TABLE employees_hash ADD CONSTRAINT employees_hash_unique_id UNIQUE (id, age);
  )";

  ASSERT_RESULT(RunPsqlCommand(main_script));

  const string backup_dir = GetTempDir("backup_unique");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  // Backup using the --use_tablespaces flag
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", backup_keyspace, "--use_tablespaces",
       "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "--use_tablespaces",
       "restore"}));

  SetDbName(restore_db_name);

  // Verify data is restored correctly
  RunPsqlCommand(
      "SELECT * FROM t1 ORDER BY a;",
      "a |  b  |   c\n"
      "---+-----+-------\n"
      " 0 | 100 | text0\n"
      " 1 | 101 | text1\n"
      " 2 | 102 | text2\n"
      " 3 | 103 | text3\n"
      " 4 | 104 | text4\n"
      "(5 rows)");

  RunPsqlCommand(
      "SELECT * FROM t2 ORDER BY a;",
      "a |  b  |    c\n"
      "---+-----+---------\n"
      " 0 | 200 | unique0\n"
      " 1 | 201 | unique1\n"
      " 2 | 202 | unique2\n"
      " 3 | 203 | unique3\n"
      " 4 | 204 | unique4\n"
      "(5 rows)");

  RunPsqlCommand(
      "SELECT * FROM t3 ORDER BY a;",
      "a |  b  |   c\n"
      "---+-----+--------\n"
      " 0 | 300 | combo0\n"
      " 1 | 301 | combo1\n"
      " 2 | 302 | combo2\n"
      " 3 | 303 | combo3\n"
      " 4 | 304 | combo4\n"
      "(5 rows)");

  RunPsqlCommand(
      "SELECT * FROM t4 ORDER BY a;",
      "a |  b  |    c\n"
      "---+-----+----------\n"
      " 0 | 400 | default0\n"
      " 1 | 401 | default1\n"
      " 2 | 402 | default2\n"
      " 3 | 403 | default3\n"
      " 4 | 404 | default4\n"
      "(5 rows)");

  // Verify table structures with unique indexes
  RunPsqlCommand(
      " \\d t1",
      R"#(
                    Table "public.t1"
   Column |  Type   | Collation | Nullable | Default
  --------+---------+-----------+----------+---------
   a      | integer |           | not null |
   b      | integer |           |          |
   c      | text    |           |          |
  Indexes:
      "t1_pkey" PRIMARY KEY, lsm (a ASC), tablespace "tsp1", colocation: true
      "t1_b_key" UNIQUE CONSTRAINT, lsm (b ASC), colocation: true
  Tablespace: "tsp1"
  Colocation: true
  )#");

  RunPsqlCommand(
      " \\d t2",
      R"#(
                    Table "public.t2"
   Column |  Type   | Collation | Nullable | Default
  --------+---------+-----------+----------+---------
   a      | integer |           | not null |
   b      | integer |           |          |
   c      | text    |           |          |
  Indexes:
      "t2_pkey" PRIMARY KEY, lsm (a ASC), tablespace "tsp2", colocation: true
      "t2_c_key" UNIQUE CONSTRAINT, lsm (c ASC), colocation: true
  Tablespace: "tsp2"
  Colocation: true
  )#");

  RunPsqlCommand(
      " \\d t3",
      R"#(
                    Table "public.t3"
   Column |  Type   | Collation | Nullable | Default
  --------+---------+-----------+----------+---------
   a      | integer |           | not null |
   b      | integer |           |          |
   c      | text    |           |          |
  Indexes:
      "t3_pkey" PRIMARY KEY, lsm (a ASC), tablespace "tsp3", colocation: true
      "t3_b_c_key" UNIQUE CONSTRAINT, lsm (b ASC, c ASC), colocation: true
  Tablespace: "tsp3"
  Colocation: true
  )#");

  RunPsqlCommand(
      " \\d t4",
      R"#(
                    Table "public.t4"
   Column |  Type   | Collation | Nullable | Default
  --------+---------+-----------+----------+---------
   a      | integer |           | not null |
   b      | integer |           |          |
   c      | text    |           |          |
  Indexes:
      "t4_pkey" PRIMARY KEY, lsm (a ASC), colocation: true
      "t4_b_key" UNIQUE CONSTRAINT, lsm (b ASC), colocation: true
  Colocation: true
  )#");

  // Validate unique constraint indexes using yb_index_check
  RunPsqlCommand(
      "SELECT yb_index_check('t1_b_key'::regclass);",
      "yb_index_check\n"
      "----------------\n"
      "(0 rows)");

  RunPsqlCommand(
      "SELECT yb_index_check('t2_c_key'::regclass);",
      "yb_index_check\n"
      "----------------\n"
      "(0 rows)");

  RunPsqlCommand(
      "SELECT yb_index_check('t3_b_c_key'::regclass);",
      "yb_index_check\n"
      "----------------\n"
      "(0 rows)");

  RunPsqlCommand(
      "SELECT yb_index_check('t4_b_key'::regclass);",
      "yb_index_check\n"
      "----------------\n"
      "(0 rows)");

  // Validate indexes by performing index-only scans
  RunPsqlCommand(
      "/*+ IndexOnlyScan(t1 t1_b_key) */ SELECT * FROM t1 WHERE b = 102;",
      "a |  b  |   c\n"
      "---+-----+-------\n"
      " 2 | 102 | text2\n"
      "(1 row)");

  RunPsqlCommand(
      "/*+ IndexOnlyScan(t2 t2_c_key) */ SELECT * FROM t2 WHERE c = 'unique3';",
      "a |  b  |    c\n"
      "---+-----+---------\n"
      " 3 | 203 | unique3\n"
      "(1 row)");

  RunPsqlCommand(
      "/*+ IndexOnlyScan(t3 t3_b_c_key) */ SELECT * FROM t3 WHERE b = 301 AND c = 'combo1';",
      "a |  b  |   c\n"
      "---+-----+--------\n"
      " 1 | 301 | combo1\n"
      "(1 row)");

  RunPsqlCommand(
      "/*+ IndexOnlyScan(t4 t4_b_key) */ SELECT * FROM t4 WHERE b = 403;",
      "a |  b  |    c\n"
      "---+-----+----------\n"
      " 3 | 403 | default3\n"
      "(1 row)");

  auto query = R"(
SELECT /*+ IndexOnlyScan(employees_hash_age_changes_25 employees_hash_age_changes_25_id_age_key) */
COUNT(*) FROM employees_hash_age_changes_25;
  )";
  RunPsqlCommand(query,
      " count  \n"
      "-------\n"
      "     1  \n"
      "(1 row)");
}

// Test backup/restore of geo-partitioned colocated tables with tablespace information.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupGeoPartitionedColocatedTablesWithTablespaces)) {
  const std::string backup_db_name = "backup_db";
  const std::string restore_db_name = "restore_db";
  SetupColocatedGeoPartitionedTables(backup_db_name);

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  auto select_t1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1 ORDER BY a;"));
  auto select_t1_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;"));
  auto select_t1_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;"));
  auto select_t1_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;"));
  auto select_t1_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;"));

  auto select_t2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2 ORDER BY a;"));
  auto select_t2_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;"));
  auto select_t2_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;"));
  auto select_t2_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;"));
  auto select_t2_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;"));

  auto desc_t1 = ASSERT_RESULT(RunPsqlCommand("\\d t1"));
  auto desc_t1_1 = ASSERT_RESULT(RunPsqlCommand("\\d t1_1"));
  auto desc_t1_2 = ASSERT_RESULT(RunPsqlCommand("\\d t1_2"));
  auto desc_t1_3 = ASSERT_RESULT(RunPsqlCommand("\\d t1_3"));
  auto desc_t1_default = ASSERT_RESULT(RunPsqlCommand("\\d t1_default"));

  auto desc_t2 = ASSERT_RESULT(RunPsqlCommand("\\d t2"));
  auto desc_t2_1 = ASSERT_RESULT(RunPsqlCommand("\\d t2_1"));
  auto desc_t2_2 = ASSERT_RESULT(RunPsqlCommand("\\d t2_2"));
  auto desc_t2_3 = ASSERT_RESULT(RunPsqlCommand("\\d t2_3"));
  auto desc_t2_default = ASSERT_RESULT(RunPsqlCommand("\\d t2_default"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", backup_keyspace,
       "create"}));

  SetDbName("yugabyte");
  ASSERT_NO_FATALS(RunPsqlCommand("DROP DATABASE backup_db", "DROP DATABASE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp1", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp2", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp3", "DROP TABLESPACE"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", restore_keyspace,
       "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", select_t1);
  RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;", select_t1_1);
  RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;", select_t1_2);
  RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;", select_t1_3);
  RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;", select_t1_default);

  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", select_t2);
  RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;", select_t2_1);
  RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;", select_t2_2);
  RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;", select_t2_3);
  RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;", select_t2_default);

  RunPsqlCommand("\\d t1", desc_t1);
  RunPsqlCommand("\\d t1_1", desc_t1_1);
  RunPsqlCommand("\\d t1_2", desc_t1_2);
  RunPsqlCommand("\\d t1_3", desc_t1_3);
  RunPsqlCommand("\\d t1_default", desc_t1_default);

  RunPsqlCommand("\\d t2", desc_t2);
  RunPsqlCommand("\\d t2_1", desc_t2_1);
  RunPsqlCommand("\\d t2_2", desc_t2_2);
  RunPsqlCommand("\\d t2_3", desc_t2_3);
  RunPsqlCommand("\\d t2_default", desc_t2_default);

  RunPsqlCommand(
      "\\dgrt",
      R"#(                   List of tablegroup tables
      Group Name    | Group Owner |    Name    | Type  |  Owner
  ------------------+-------------+------------+-------+----------
   colocation_16388 | postgres    | t1_1       | table | yugabyte
   colocation_16388 | postgres    | t2_1       | table | yugabyte
   colocation_16389 | postgres    | t2_2       | table | yugabyte
   colocation_16389 | postgres    | t1_2       | table | yugabyte
   colocation_16390 | postgres    | t2_3       | table | yugabyte
   colocation_16390 | postgres    | t1_3       | table | yugabyte
   default          | postgres    | t2         | table | yugabyte
   default          | postgres    | t1_default | table | yugabyte
   default          | postgres    | t1         | table | yugabyte
   default          | postgres    | t2_default | table | yugabyte
  (10 rows)
  )#");
}

// Test backup/restore of geo-partitioned colocated tables without tablespace information.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupGeoPartitionedColocatedTablesWithoutTablespaces)) {
  const std::string backup_db_name = "backup_db";
  const std::string restore_db_name = "restore_db";
  SetupColocatedGeoPartitionedTables(backup_db_name);

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  auto select_t1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1 ORDER BY a;"));
  auto select_t1_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;"));
  auto select_t1_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;"));
  auto select_t1_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;"));
  auto select_t1_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;"));

  auto select_t2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2 ORDER BY a;"));
  auto select_t2_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;"));
  auto select_t2_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;"));
  auto select_t2_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;"));
  auto select_t2_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;"));

  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace, "create"}));

  SetDbName("yugabyte");
  ASSERT_NO_FATALS(RunPsqlCommand("DROP DATABASE backup_db", "DROP DATABASE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp1", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp2", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp3", "DROP TABLESPACE"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", select_t1);
  RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;", select_t1_1);
  RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;", select_t1_2);
  RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;", select_t1_3);
  RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;", select_t1_default);

  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", select_t2);
  RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;", select_t2_1);
  RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;", select_t2_2);
  RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;", select_t2_3);
  RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;", select_t2_default);

  RunPsqlCommand(
      "\\d t1",
      R"#(
                    Partitioned table "public.t1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition key: LIST (region)
    Indexes:
        "t1_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Number of partitions: 4 (Use \d+ to list them.)
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t1_1",
      R"#(
                           Table "public.t1_1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('USWEST')
    Indexes:
        "t1_1_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t1_2",
      R"#(
                         Table "public.t1_2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('USEAST')
    Indexes:
        "t1_2_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t1_3", R"#(
                         Table "public.t1_3"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('APSOUTH')
    Indexes:
        "t1_3_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t1_default", R"#(
                      Table "public.t1_default"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 DEFAULT
    Indexes:
        "t1_default_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t2",
      R"#(
                    Partitioned table "public.t2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition key: LIST (region)
    Indexes:
        "t2_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Number of partitions: 4 (Use \d+ to list them.)
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t2_1",
      R"#(
                           Table "public.t2_1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('USWEST')
    Indexes:
        "t2_1_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t2_2",
      R"#(
                         Table "public.t2_2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('USEAST')
    Indexes:
        "t2_2_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t2_3", R"#(
                         Table "public.t2_3"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('APSOUTH')
    Indexes:
        "t2_3_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t2_default", R"#(
                      Table "public.t2_default"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 DEFAULT
    Indexes:
        "t2_default_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\dgrt",
      R"#(
                             List of tablegroup tables
            Group Name        | Group Owner |    Name    | Type  |  Owner
    --------------------------+-------------+------------+-------+----------
     colocation_restore_16393 | postgres    | t1_1       | table | yugabyte
     colocation_restore_16393 | postgres    | t2_1       | table | yugabyte
     colocation_restore_16399 | postgres    | t2_2       | table | yugabyte
     colocation_restore_16399 | postgres    | t1_2       | table | yugabyte
     colocation_restore_16405 | postgres    | t2_3       | table | yugabyte
     colocation_restore_16405 | postgres    | t1_3       | table | yugabyte
     default                  | postgres    | t2         | table | yugabyte
     default                  | postgres    | t1_default | table | yugabyte
     default                  | postgres    | t1         | table | yugabyte
     default                  | postgres    | t2_default | table | yugabyte
    (10 rows)
  )#");

  // Assert that all the tablegroups are in default tablespace (grptablespace == 0)
  RunPsqlCommand(
      "SELECT * FROM pg_yb_tablegroup;",
      R"#(
        oid  |         grpname          | grpowner | grptablespace | grpacl | grpoptions
      -------+--------------------------+----------+---------------+--------+------------
       16387 | default                  |       10 |             0 |        |
       16393 | colocation_restore_16393 |       10 |             0 |        |
       16399 | colocation_restore_16399 |       10 |             0 |        |
       16405 | colocation_restore_16405 |       10 |             0 |        |
      (4 rows)
    )#");
}

TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupGeoPartitionedMixColocatedTablesWithTablespaces)) {
  const std::string backup_db_name = "backup_db";
  const std::string restore_db_name = "restore_db";
  SetupMixColocatedGeoPartitionedTables(backup_db_name);

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  auto select_t1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1 ORDER BY a;"));
  auto select_t1_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;"));
  auto select_t1_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;"));
  auto select_t1_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;"));
  auto select_t1_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;"));

  auto select_t2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2 ORDER BY a;"));
  auto select_t2_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;"));
  auto select_t2_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;"));
  auto select_t2_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;"));
  auto select_t2_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;"));

  auto desc_t1 = ASSERT_RESULT(RunPsqlCommand("\\d t1"));
  auto desc_t1_1 = ASSERT_RESULT(RunPsqlCommand("\\d t1_1"));
  auto desc_t1_2 = ASSERT_RESULT(RunPsqlCommand("\\d t1_2"));
  auto desc_t1_3 = ASSERT_RESULT(RunPsqlCommand("\\d t1_3"));
  auto desc_t1_default = ASSERT_RESULT(RunPsqlCommand("\\d t1_default"));

  auto desc_t2 = ASSERT_RESULT(RunPsqlCommand("\\d t2"));
  auto desc_t2_1 = ASSERT_RESULT(RunPsqlCommand("\\d t2_1"));
  auto desc_t2_2 = ASSERT_RESULT(RunPsqlCommand("\\d t2_2"));
  auto desc_t2_3 = ASSERT_RESULT(RunPsqlCommand("\\d t2_3"));
  auto desc_t2_default = ASSERT_RESULT(RunPsqlCommand("\\d t2_default"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", backup_keyspace,
       "create"}));

  SetDbName("yugabyte");
  ASSERT_NO_FATALS(RunPsqlCommand("DROP DATABASE backup_db", "DROP DATABASE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp1", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp2", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp3", "DROP TABLESPACE"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace", restore_keyspace,
       "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", select_t1);
  RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;", select_t1_1);
  RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;", select_t1_2);
  RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;", select_t1_3);
  RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;", select_t1_default);

  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", select_t2);
  RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;", select_t2_1);
  RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;", select_t2_2);
  RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;", select_t2_3);
  RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;", select_t2_default);

  RunPsqlCommand("\\d t1", desc_t1);
  RunPsqlCommand("\\d t1_1", desc_t1_1);
  RunPsqlCommand("\\d t1_2", desc_t1_2);
  RunPsqlCommand("\\d t1_3", desc_t1_3);
  RunPsqlCommand("\\d t1_default", desc_t1_default);

  RunPsqlCommand("\\d t2", desc_t2);
  RunPsqlCommand("\\d t2_1", desc_t2_1);
  RunPsqlCommand("\\d t2_2", desc_t2_2);
  RunPsqlCommand("\\d t2_3", desc_t2_3);
  RunPsqlCommand("\\d t2_default", desc_t2_default);

  RunPsqlCommand(
      "\\dgrt",
      R"#(                List of tablegroup tables
        Group Name    | Group Owner | Name | Type  |  Owner
    ------------------+-------------+------+-------+----------
     colocation_16389 | postgres    | t1_2 | table | yugabyte
     colocation_16390 | postgres    | t1_3 | table | yugabyte
     default          | postgres    | t1   | table | yugabyte
     default          | postgres    | t2   | table | yugabyte
    (4 rows)
  )#");
}

// Test backup/restore of geo-partitioned colocated tables without tablespace information.
TEST_F(
    YBBackupTestColocatedTablesWithTablespaces,
    YB_DISABLE_TEST_IN_SANITIZERS(TestBackupGeoPartitionedMixColocatedTablesWithoutTablespaces)) {
  const std::string backup_db_name = "backup_db";
  const std::string restore_db_name = "restore_db";
  SetupMixColocatedGeoPartitionedTables(backup_db_name);

  const string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);

  auto select_t1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1 ORDER BY a;"));
  auto select_t1_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;"));
  auto select_t1_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;"));
  auto select_t1_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;"));
  auto select_t1_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;"));

  auto select_t2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2 ORDER BY a;"));
  auto select_t2_1 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;"));
  auto select_t2_2 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;"));
  auto select_t2_3 = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;"));
  auto select_t2_default = ASSERT_RESULT(RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;"));

  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace, "create"}));

  SetDbName("yugabyte");
  ASSERT_NO_FATALS(RunPsqlCommand("DROP DATABASE backup_db", "DROP DATABASE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp1", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp2", "DROP TABLESPACE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLESPACE tsp3", "DROP TABLESPACE"));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"}));

  SetDbName(restore_db_name);

  RunPsqlCommand("SELECT * FROM t1 ORDER BY a;", select_t1);
  RunPsqlCommand("SELECT * FROM t1_1 ORDER BY a;", select_t1_1);
  RunPsqlCommand("SELECT * FROM t1_2 ORDER BY a;", select_t1_2);
  RunPsqlCommand("SELECT * FROM t1_3 ORDER BY a;", select_t1_3);
  RunPsqlCommand("SELECT * FROM t1_default ORDER BY a;", select_t1_default);

  RunPsqlCommand("SELECT * FROM t2 ORDER BY a;", select_t2);
  RunPsqlCommand("SELECT * FROM t2_1 ORDER BY a;", select_t2_1);
  RunPsqlCommand("SELECT * FROM t2_2 ORDER BY a;", select_t2_2);
  RunPsqlCommand("SELECT * FROM t2_3 ORDER BY a;", select_t2_3);
  RunPsqlCommand("SELECT * FROM t2_default ORDER BY a;", select_t2_default);

  RunPsqlCommand(
      "\\d t1",
      R"#(
                    Partitioned table "public.t1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition key: LIST (region)
    Indexes:
        "t1_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Number of partitions: 4 (Use \d+ to list them.)
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t1_1",
      R"#(
                           Table "public.t1_1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('USWEST')
    Indexes:
        "t1_1_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand(
      "\\d t1_2",
      R"#(
                         Table "public.t1_2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('USEAST')
    Indexes:
        "t1_2_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t1_3", R"#(
                         Table "public.t1_3"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 FOR VALUES IN ('APSOUTH')
    Indexes:
        "t1_3_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Colocation: true
  )#");

  RunPsqlCommand("\\d t1_default", R"#(
                      Table "public.t1_default"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t1 DEFAULT
    Indexes:
        "t1_default_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand(
      "\\d t2",
      R"#(
                    Partitioned table "public.t2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition key: LIST (region)
    Indexes:
        "t2_pkey" PRIMARY KEY, lsm (a ASC, region ASC), colocation: true
    Number of partitions: 4 (Use \d+ to list them.)
    Colocation: true
  )#");

  RunPsqlCommand(
      "\\d t2_1",
      R"#(
                           Table "public.t2_1"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('USWEST')
    Indexes:
        "t2_1_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand(
      "\\d t2_2",
      R"#(
                         Table "public.t2_2"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('USEAST')
    Indexes:
        "t2_2_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand("\\d t2_3", R"#(
                         Table "public.t2_3"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 FOR VALUES IN ('APSOUTH')
    Indexes:
        "t2_3_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand("\\d t2_default", R"#(
                      Table "public.t2_default"
     Column |       Type        | Collation | Nullable | Default
    --------+-------------------+-----------+----------+---------
     a      | integer           |           | not null |
     region | character varying |           | not null |
     c      | integer           |           |          |
    Partition of: t2 DEFAULT
    Indexes:
        "t2_default_pkey" PRIMARY KEY, lsm (a ASC, region ASC)
  )#");

  RunPsqlCommand(
      "\\dgrt",
      R"#(
                             List of tablegroup tables
            Group Name        | Group Owner | Name | Type  |  Owner
    --------------------------+-------------+------+-------+----------
     colocation_restore_16398 | postgres    | t1_2 | table | yugabyte
     colocation_restore_16404 | postgres    | t1_3 | table | yugabyte
     default                  | postgres    | t1   | table | yugabyte
     default                  | postgres    | t2   | table | yugabyte
    (4 rows)
  )#");

  // Assert that all the tablegroups are in default tablespace (grptablespace == 0)
  RunPsqlCommand(
      "SELECT * FROM pg_yb_tablegroup;",
      R"#(
        oid  |         grpname          | grpowner | grptablespace | grpacl | grpoptions
      -------+--------------------------+----------+---------------+--------+------------
       16387 | default                  |       10 |             0 |        |
       16398 | colocation_restore_16398 |       10 |             0 |        |
       16404 | colocation_restore_16404 |       10 |             0 |        |
      (3 rows)
    )#");
}

class YBBackupPartitioningVersionTest : public YBBackupTest {
 protected:
  Result<uint32_t> GetTablePartitioningVersion(const client::YBTableName& yb_table_name) {
    const auto table_info = VERIFY_RESULT(client_->GetYBTableInfo(yb_table_name));
    return table_info.schema.table_properties().partitioning_version();
  }

  Result<uint32_t> GetTablePartitioningVersion(const std::string& table_name,
      const std::string& log_prefix, const std::string& ns = std::string()) {
    const auto yb_table_name = VERIFY_RESULT(GetTableName(table_name, log_prefix, ns));
    return GetTablePartitioningVersion(yb_table_name);
  }

  Status ForceSetPartitioningVersion(const int32_t version) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_partitioning_version) = version;
    for (auto ms : cluster_->master_daemons()) {
      ms->Shutdown();
      ms->mutable_flags()->push_back(Format("--TEST_partitioning_version=$0", version));
      RETURN_NOT_OK(ms->Restart());
    }
    for (auto ts : cluster_->tserver_daemons()) {
      ts->Shutdown();
      ts->mutable_flags()->push_back(Format("--TEST_partitioning_version=$0", version));
      RETURN_NOT_OK(ts->Restart());
    }
    return cluster_->WaitForTabletServerCount(GetNumTabletServers(), kDefaultTimeout);
  }

  string default_db_ = "yugabyte";
};

TEST_F_EX(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYCQLPartitioningVersion),
    YBBackupPartitioningVersionTest) {
  // The test checks that partitioning_version is restored correctly for the tables backuped before
  // the next increment of the partitioning_version.
  constexpr auto kKeyspace0 = "keyspace0";
  constexpr auto kKeyspace1 = "keyspace1";

  // 1) Create a table with partitioning_version == 0.
  ASSERT_OK(ForceSetPartitioningVersion(0));
  const client::YBTableName kTableNameV0(YQL_DATABASE_CQL, kKeyspace0, "mytbl0");
  client::TableHandle table_0;
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(3), client_.get(), &table_0, kTableNameV0);
  auto partitioning_version = ASSERT_RESULT(GetTablePartitioningVersion(kTableNameV0));
  ASSERT_EQ(0, partitioning_version);

  // 2) Force backuping.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", kKeyspace0, "create"}));

  // 3) Simulate cluster upgrade with new partitioning_version and restore.
  ASSERT_OK(ForceSetPartitioningVersion(1));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", kKeyspace1, "restore"}));

  // 4) Make sure new table is created with a new patitioninig version.
  const client::YBTableName kTableNameV1(YQL_DATABASE_CQL, kKeyspace1, "mytbl1");
  client::TableHandle table_1;
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(3), client_.get(), &table_1, kTableNameV1);
  partitioning_version = ASSERT_RESULT(GetTablePartitioningVersion(kTableNameV1));
  ASSERT_EQ(1, partitioning_version);

  // 5) Make sure old table has been restored with the old patitioninig version.
  const client::YBTableName kTableNameV0_Restored(YQL_DATABASE_CQL, kKeyspace1, "mytbl0");
  partitioning_version = ASSERT_RESULT(GetTablePartitioningVersion(kTableNameV0_Restored));
  ASSERT_EQ(0, partitioning_version);

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLPartitioningVersion),
    YBBackupPartitioningVersionTest) {
  // The test checks that range partitions are restored correctly depending on partitioning_version.

  // 1) Create a table with partitioning_version == 0.
  ASSERT_OK(ForceSetPartitioningVersion(0));
  const std::vector<std::string> expected_splits_tblv0 = {
      bytes_to_str("\x48\x80\x00\x00\x64\x21"), /* 100 */
      bytes_to_str("\x48\x80\x00\x00\xc8\x21") /* 200 */};
  const std::vector<std::string> expected_splits_idx1v0 = {
      bytes_to_str("\x61\x86\xff\xff\x21"), /* 'y' */
      bytes_to_str("\x61\x8f\xff\xff\x21"), /* 'p' */
      bytes_to_str("\x61\x9a\xff\xff\x21") /* 'e' */};
  const std::vector<std::string> expected_splits_idx2v0 = {
      bytes_to_str("\x53\x78\x79\x7a\x00\x00\x21") /* 'xyz' */};

  // 1.1) Create regular tablets and check partitoning verison and structure.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE tblr0 (k INT, v TEXT, PRIMARY KEY (k ASC))")));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("tblr0", "pre-backup")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblr0")), {}));
  ASSERT_NO_FATALS(CreateTable(Format(
      "CREATE TABLE tblv0 (k INT, v TEXT, PRIMARY KEY (k ASC)) SPLIT AT VALUES ((100), (200))")));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("tblv0", "pre-backup")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblv0")),
      expected_splits_tblv0));

  // 1.2) Create indexes and check partitoning verison and structure.
  ASSERT_NO_FATALS(CreateIndex(
      Format("CREATE INDEX idx1v0 ON tblv0 (v DESC) SPLIT AT VALUES (('y'), ('p'), ('e'))")));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("idx1v0", "pre-backup")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx1v0")),
      expected_splits_idx1v0));
  ASSERT_NO_FATALS(
      CreateIndex(Format("CREATE UNIQUE INDEX idx2v0 ON tblv0 (v ASC) SPLIT AT VALUES (('xyz'))")));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("idx2v0", "pre-backup")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx2v0")),
      expected_splits_idx2v0));

  // 2) Force backuping.
  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // 3) Simulate cluster upgrade with new partitioning_version and restore. Index tables with
  //    partitioning version above 0 should contain additional `null` value for a hidden columns
  //    `ybuniqueidxkeysuffix` or `ybidxbasectid`.
  ASSERT_OK(ForceSetPartitioningVersion(1));
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // 4) Make sure new tables are created with a new patitioning version.
  // 4.1) Create regular tablet and check partitioning verison and structure.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE tblr1 (k INT, v TEXT, PRIMARY KEY (k ASC))")));
  ASSERT_EQ(1, ASSERT_RESULT(GetTablePartitioningVersion("tblr1", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblr1")), {}));
  ASSERT_NO_FATALS(CreateTable(
      Format("CREATE TABLE tblv1 (k INT, v TEXT, PRIMARY KEY (k ASC)) SPLIT AT VALUES ((10))")));
  ASSERT_EQ(1, ASSERT_RESULT(GetTablePartitioningVersion("tblv1", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblv1")),
      {bytes_to_str("\x48\x80\x00\x00\x0a\x21"), /* 10 */}));

  // 4.2) Create indexes and check partitoning verison and structure.
  ASSERT_NO_FATALS(
      CreateIndex(Format("CREATE INDEX idx1v1 ON tblv1 (v ASC) SPLIT AT VALUES (('de'), ('op'))")));
  ASSERT_EQ(1, ASSERT_RESULT(GetTablePartitioningVersion("idx1v1", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx1v1")),
      {bytes_to_str("\x53\x64\x65\x00\x00\x00\x21"), /* 'de', -Inf */
       bytes_to_str("\x53\x6f\x70\x00\x00\x00\x21"),
       /* 'op', -Inf */}));
  ASSERT_NO_FATALS(CreateIndex(
      Format("CREATE UNIQUE INDEX idx2v1 ON tblv1 (v DESC) SPLIT AT VALUES (('pp'), ('cc'))")));
  ASSERT_EQ(1, ASSERT_RESULT(GetTablePartitioningVersion("idx2v1", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx2v1")),
      {bytes_to_str("\x61\x8f\x8f\xff\xff\x00\x21"), /* 'pp', -Inf */
       bytes_to_str("\x61\x9c\x9c\xff\xff\x00\x21"),
       /* 'cc', -Inf */}));

  // 5) Make sure old tables have been restored with the old patitioning version and structure
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("tblr0", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblr0")), {}));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("tblv0", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "tblv0")),
      expected_splits_tblv0));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("idx1v0", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx1v0")),
      expected_splits_idx1v0));
  ASSERT_EQ(0, ASSERT_RESULT(GetTablePartitioningVersion("idx2v0", "post-restore")));
  ASSERT_TRUE(CheckPartitions(
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, "idx2v0")),
      expected_splits_idx2v0));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBBackupTableOwnedVectorReverseMappingTest : public YBBackupTest {
 protected:
  Result<bool> GetTableOwnsVectorReverseMapping(
      const std::string& table_name, const std::string& log_prefix, const std::string& ns = {}) {
    const auto yb_table_name = VERIFY_RESULT(GetTableName(table_name, log_prefix, ns));
    const auto table_info = VERIFY_RESULT(client_->GetYBTableInfo(yb_table_name));
    return table_info.schema.table_properties().owns_vector_reverse_mapping();
  }

  Status ForceSetTableOwnedVectorReverseMapping(int32_t value) {
    for (auto ms : cluster_->master_daemons()) {
      ms->Shutdown();
      ms->mutable_flags()->push_back(Format("--TEST_table_owned_vector_reverse_mapping=$0", value));
      RETURN_NOT_OK(ms->Restart());
    }
    return cluster_->WaitForTabletServerCount(GetNumTabletServers(), kDefaultTimeout);
  }

  const std::string default_db_ = "yugabyte";
};

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLTableOwnedVectorReverseMapping),
    YBBackupTableOwnedVectorReverseMappingTest) {
  // Verify owns_vector_reverse_mapping is restored from backup metadata even when the master's
  // create-time TEST flag differs at restore time. The vector column is not needed to check the
  // reverse mapping ownership behavior.
  constexpr auto kTableOwned = "tbl_table_owned";
  constexpr auto kTableLegacy = "tbl_legacy";
  constexpr auto kTableNew = "tbl_new";

  // 1) Create one table-owned and one legacy base table.
  ASSERT_OK(ForceSetTableOwnedVectorReverseMapping(1));
  SetDbName(default_db_);
  ASSERT_NO_FATALS(CreateTable(Format(
    "CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableOwned)));

  ASSERT_OK(ForceSetTableOwnedVectorReverseMapping(0));
  ASSERT_NO_FATALS(CreateTable(Format(
     "CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableLegacy)));

  ASSERT_TRUE(ASSERT_RESULT(GetTableOwnsVectorReverseMapping(kTableOwned, "pre-backup")));
  ASSERT_FALSE(ASSERT_RESULT(GetTableOwnsVectorReverseMapping(kTableLegacy, "pre-backup")));

  // 2) Backup.
  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // 3) Flip the create-time flag and restore. RecreateTable would stamp the current flag value,
  // but ImportTableEntry must overwrite it from snapshot metadata.
  ASSERT_OK(ForceSetTableOwnedVectorReverseMapping(1));
  DropPsqlDatabase(default_db_);
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // 4) Restored tables keep the values from the backup.
  ASSERT_TRUE(ASSERT_RESULT(GetTableOwnsVectorReverseMapping(kTableOwned, "post-restore")));
  ASSERT_FALSE(ASSERT_RESULT(GetTableOwnsVectorReverseMapping(kTableLegacy, "post-restore")));

  // 5) A newly created table uses the current cluster flag (enabled).
  SetDbName(default_db_);
  ASSERT_NO_FATALS(CreateTable(Format(
      "CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableNew)));
  ASSERT_TRUE(ASSERT_RESULT(
      GetTableOwnsVectorReverseMapping(kTableNew, "post-restore", default_db_)));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBBackupTestOneTablet : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--enable_automatic_tablet_splitting=false");
    options->extra_tserver_flags.push_back("--ycql_num_tablets=1");
    options->extra_tserver_flags.push_back("--ysql_num_tablets=1");
  }

  string default_db_ = "yugabyte";
};

// Test that backups taken after a tablet has been split but before the child tablets are compacted
// don't expose the extra data in the child tablets when queried.
TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestScanSplitTableAfterRestore),
    YBBackupTestOneTablet) {
  const string table_name = "mytbl";

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "true"));

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table_name)));

  int row_count = 200;
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) AS i", table_name, row_count),
      row_count));
  ASSERT_OK(cluster_->WaitForAllIntentsApplied(10s));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);

  // Flush table because it is necessary for manual tablet split.
  auto table_id = ASSERT_RESULT(GetTableId(table_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({table_id}));

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, table_name, /* wait_for_parent_deletion */ false, tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);

  // Create backup, unset skip flag, and restore to a new db.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "false"));
  std::string db_name = "yugabyte_new";
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", db_name), "restore"}));

  // Sanity check the tablet count.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(db_name, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);
  SetDbName(db_name);
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT count(*) FROM $0", table_name),
      R"#(
           count
          -------
             200
          (1 row)
      )#"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 WHERE v = 2", table_name),
      R"#(
           k | v
          ---+---
           2 | 2
          (1 row)
      )#"));
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestRestoreUncompactedChildTabletAndSplit),
    YBBackupTestOneTablet) {
  const string table_name = "mytbl";

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "true"));
  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table_name)));
  int row_count = 200;
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) AS i", table_name, row_count),
      row_count));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);

  // Wait for intents and flush table because it is necessary for manual tablet split.
  ASSERT_OK(cluster_->WaitForAllIntentsApplied(10s));
  auto table_id = ASSERT_RESULT(GetTableId(table_name, "pre-split"));
  ASSERT_OK(client_->FlushTables({table_id}));
  constexpr bool kWaitForParentDeletion = false;
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      default_db_, table_name, /* wait_for_parent_deletion */ kWaitForParentDeletion,
      tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), /* expected_num_tablets = */ 2);

  // Create backup, unset skip flag, and restore to a new db.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "false"));
  std::string db_name = "yugabyte_new";
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", db_name), "restore"}));

  // Sanity check the tablet count.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(db_name, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablets[0].tablet_id()));
  // Wait for compaction to complete.
  ASSERT_OK(WaitForTabletPostSplitCompacted(leader_idx, tablets[0].tablet_id()));
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      db_name, table_name, /* wait_for_parent_deletion */ kWaitForParentDeletion,
      tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(db_name, table_name));
  ASSERT_EQ(tablets.size(), /* expected_num_tablets = */ 3);
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestReplicaIdentityAfterRestore),
    YBBackupTestOneTablet) {
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_enable_replica_identity", "true"));

  ASSERT_OK(cluster_->SetFlagOnMasters("ysql_yb_enable_replica_identity", "true"));

  const string table_name = "mytbl";

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table_name)));

  ASSERT_RESULT(RunPsqlCommand("ALTER TABLE mytbl REPLICA IDENTITY FULL"));
  ASSERT_NO_FATALS(RunPsqlCommand("SELECT relreplident FROM pg_class WHERE oid = 'mytbl'::regclass",
  R"#(
    relreplident
   --------------
    f
   (1 row)
  )#"));

  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(default_db_, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  std::string db_name = "yugabyte_new";
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", db_name), "restore"}));

  // Sanity check the tablet count.
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(db_name, table_name));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);
  SetDbName(db_name);

  ASSERT_NO_FATALS(RunPsqlCommand("SELECT relreplident FROM pg_class WHERE oid = 'mytbl'::regclass",
  R"#(
    relreplident
   --------------
    f
   (1 row)
  )#"));
}

class YBLegacyColocatedDBBackupTest : public YBBackupTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--ysql_legacy_colocated_database_creation=true");
  }
};

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestColocationDuplication)) {
  TestColocatedDBBackupRestore();
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F_EX(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestLegacyColocatedDBColocationDuplication),
          YBLegacyColocatedDBBackupTest) {
  TestColocatedDBBackupRestore();
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestBackupChecksumsDisabled)) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v TEXT)"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (100, 'foo')"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (101, 'bar')"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (102, 'cab')"));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "--disable_checksums",
       "create"}));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (999, 'foo')"));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "--disable_checksums",
       "restore"}));

  SetDbName("yugabyte_new");  // Connecting to the second DB from the moment.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl ORDER BY k",
      R"#(
          k  |  v
        -----+-----
         100 | foo
         101 | bar
         102 | cab
        (3 rows)
      )#"));
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

YB_STRONGLY_TYPED_BOOL(SourceDatabaseIsColocated);
YB_STRONGLY_TYPED_BOOL(PackedRowsEnabled);

class YBBackupTestWithPackedRowsAndColocation :
    public YBBackupTest,
    public ::testing::WithParamInterface<std::tuple<PackedRowsEnabled, SourceDatabaseIsColocated>> {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    if (std::get<0>(GetParam())) {
      // Add flags to enable packed row feature.
      options->extra_master_flags.push_back("--enable_automatic_tablet_splitting=false");
      options->extra_tserver_flags.push_back("--ysql_enable_packed_row=true");
      options->extra_tserver_flags.push_back("--ysql_enable_packed_row_for_colocated_table=true");
    } else {
      options->extra_tserver_flags.push_back("--ysql_enable_packed_row=false");
      options->extra_tserver_flags.push_back("--ysql_enable_packed_row_for_colocated_table=false");
    }
  }

  void SetUp() override {
    YBBackupTest::SetUp();
    if (std::get<1>(GetParam())) {
      ASSERT_NO_FATALS(RunPsqlCommand(
          Format("CREATE DATABASE $0 WITH COLOCATION=TRUE", backup_db_name), "CREATE DATABASE"));
      SetDbName(backup_db_name);
    }
  }

  const std::string backup_db_name = std::get<1>(GetParam()) ? "colo_db" : "yugabyte";
  const std::string restore_db_name = "restored_db";
};

TEST_P(
    YBBackupTestWithPackedRowsAndColocation,
    YB_DISABLE_TEST_IN_SANITIZERS(YSQLSchemaPackingWithSnapshotGreaterVersionThanRestore)) {
  const std::string table_name = "test1";
  // Create a table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0(a INT)", table_name)));

  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (1), (2), (3)", table_name), 3));

  // Perform a series of Alters.
  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN b INT", table_name), "ALTER TABLE"));
  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (4,4), (5,5), (6,6)", table_name), 3));

  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN c INT", table_name), "ALTER TABLE"));
  ASSERT_NO_FATALS(
      InsertRows(Format("INSERT INTO $0 VALUES (7,7,7), (8,8,8), (9,9,9)", table_name), 3));

  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 RENAME COLUMN b TO d", table_name), "ALTER TABLE"));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", table_name),
      R"#(
         a | d | c
        ---+---+---
         1 |   |
         2 |   |
         3 |   |
         4 | 4 |
         5 | 5 |
         6 | 6 |
         7 | 7 | 7
         8 | 8 | 8
         9 | 9 | 9
        (9 rows)
      )#"));

  // Create some additional tables to exercise the colocation logic when mapping tables in the
  // snapshot to tables in the restored db. Only significant when the database is colocated.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE extra_table1 (k TEXT, v TEXT)", table_name)));
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE extra_table2 (k TEXT, v TEXT)", table_name)));

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", backup_db_name),
       "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restore_db_name),
       "restore"}));

  SetDbName(restore_db_name);

  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (0,0,0)", table_name), 1));

  // Check the data.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", table_name),
      R"#(
         a | d | c
        ---+---+---
         0 | 0 | 0
         1 |   |
         2 |   |
         3 |   |
         4 | 4 |
         5 | 5 |
         6 | 6 |
         7 | 7 | 7
         8 | 8 | 8
         9 | 9 | 9
        (10 rows)
      )#"));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_P(
    YBBackupTestWithPackedRowsAndColocation,
    YB_DISABLE_TEST_IN_SANITIZERS(YSQLSchemaPackingWithSnapshotLowerVersionThanRestore)) {
  const std::string table_name = "test1";
  // Create a table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0(a INT)", table_name)));

  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (1), (2), (3)", table_name), 3));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", table_name),
      R"#(
         a
        ---
         1
         2
         3
        (3 rows)
      )#"));

  // Create some additional tables to exercise the colocation logic when mapping tables in the
  // snapshot to tables in the restored db. Only significant when the database is colocated.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE extra_table1 (k TEXT, v TEXT)", table_name)));
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE extra_table2 (k TEXT, v TEXT)", table_name)));

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", backup_db_name),
       "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restore_db_name),
       "restore"}));

  SetDbName(restore_db_name);

  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (4), (5), (6)", table_name), 3));

  // Check the data.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", table_name),
      R"#(
         a
        ---
         1
         2
         3
         4
         5
         6
        (6 rows)
      )#"));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

INSTANTIATE_TEST_CASE_P(
    PackedRows, YBBackupTestWithPackedRowsAndColocation,
    ::testing::Values(std::make_tuple(PackedRowsEnabled::kTrue, SourceDatabaseIsColocated::kFalse),
        std::make_tuple(PackedRowsEnabled::kTrue, SourceDatabaseIsColocated::kTrue)));

class YBBackupCrossColocation : public YBBackupTestWithPackedRowsAndColocation {};

// TODO(Yamen): Enable test in sasnitizers tracked by GH-29039.
TEST_P(YBBackupCrossColocation, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRestoreWithInvalidIndex)) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t1 (id INT NOT NULL, c1 INT, PRIMARY KEY (id))"));
  for (int i = 0; i < 3; ++i) {
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO t1 (id, c1) VALUES ($0, $0)", i)));
  }
  ASSERT_NO_FATALS(CreateIndex("CREATE INDEX t1_c1_idx ON t1(c1)"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "UPDATE pg_index SET indisvalid='f' WHERE indexrelid = 't1_c1_idx'::regclass", "UPDATE 1"));
  const std::string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace, "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"}));

  SetDbName(restore_db_name);

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * from t1 ORDER BY id;",
      R"#(
                 id | c1
                ----+----
                  0 |  0
                  1 |  1
                  2 |  2
                (3 rows)
      )#"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT indexname from pg_indexes where schemaname = 'public'",
      R"#(
                indexname
                -----------
                 t1_pkey
                (1 row)
      )#"));
  // Try to recreate the index to ensure import_snapshot didn't import any metadata for the invalid
  // index.
  ASSERT_NO_FATALS(CreateIndex("CREATE INDEX t1_c1_idx ON t1(c1)"));
}

INSTANTIATE_TEST_CASE_P(
    CrossColocationTests, YBBackupCrossColocation,
    ::testing::Values(
        std::make_tuple(PackedRowsEnabled::kFalse, SourceDatabaseIsColocated::kFalse),
        std::make_tuple(PackedRowsEnabled::kFalse, SourceDatabaseIsColocated::kTrue)));

TEST_P(
    YBBackupTestWithPackedRowsAndColocation,
    YB_DISABLE_TEST_IN_SANITIZERS(RestoreBackupAfterOldSchemaGC)) {
  const std::string table_name = "test1";
  // Create a table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0(a INT)", table_name)));

  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (1), (2), (3)", table_name), 3));

  // Perform a series of Alters.
  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN b INT", table_name), "ALTER TABLE"));
  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO $0 VALUES (4,4), (5,5), (6,6)", table_name), 3));

  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN c INT", table_name), "ALTER TABLE"));
  ASSERT_NO_FATALS(
      InsertRows(Format("INSERT INTO $0 VALUES (7,7,7), (8,8,8), (9,9,9)", table_name), 3));

  ASSERT_NO_FATALS(
      RunPsqlCommand(Format("ALTER TABLE $0 RENAME COLUMN b TO d", table_name), "ALTER TABLE"));
  ASSERT_NO_FATALS(
      InsertRows(Format("INSERT INTO $0 VALUES (9,9,9), (10,10,10), (11,11,11)", table_name), 3));

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", backup_db_name),
       "create"}));

  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(0, {}));
  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(1, {}));
  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(2, {}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restore_db_name),
       "restore"}));

  SetDbName(restore_db_name);

  ASSERT_NO_FATALS(
      InsertRows(Format("INSERT INTO $0 VALUES (9,9,9), (10,10,10), (11,11,11)", table_name), 3));

  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(0, {}));
  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(1, {}));
  ASSERT_OK(cluster_->CompactTabletsOnSingleTServer(2, {}));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBAddColumnDefaultBackupTest : public YBBackupTestWithPackedRowsAndColocation {};

TEST_P(YBAddColumnDefaultBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLDefaultMissingValues)) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE t1 (id INT)"));
  ASSERT_NO_FATALS(InsertRows("INSERT INTO t1 VALUES (generate_series(1, 3))", 3));
  ASSERT_NO_FATALS(
      RunPsqlCommand("ALTER TABLE t1 ADD COLUMN c1 TEXT DEFAULT 'default'", "ALTER TABLE"));
  ASSERT_NO_FATALS(InsertRows("INSERT INTO t1 VALUES (generate_series(4, 6), null)", 3));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO t1 VALUES (7, 'not default')"));
  ASSERT_NO_FATALS(RunPsqlCommand("UPDATE t1 SET c1 = null WHERE id = 1", "UPDATE 1"));
  const std::string backup_dir = GetTempDir("backup");
  const auto backup_keyspace = Format("ysql.$0", backup_db_name);
  const auto restore_keyspace = Format("ysql.$0", restore_db_name);
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace, "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"}));

  SetDbName(restore_db_name);

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * from t1 ORDER BY id;",
      R"#(
                 id |     c1
                ----+-------------
                  1 |
                  2 | default
                  3 | default
                  4 |
                  5 |
                  6 |
                  7 | not default
                (7 rows)
      )#"));
}

INSTANTIATE_TEST_CASE_P(
    AddColumnDefault, YBAddColumnDefaultBackupTest,
    ::testing::Values(std::make_tuple(PackedRowsEnabled::kTrue, SourceDatabaseIsColocated::kFalse),
        std::make_tuple(PackedRowsEnabled::kTrue, SourceDatabaseIsColocated::kTrue),
        std::make_tuple(PackedRowsEnabled::kFalse, SourceDatabaseIsColocated::kFalse)));

class YBDdlAtomicityBackupTest : public YBBackupTestBase, public pgwrapper::PgDdlAtomicityTestBase {
 public:
  Status RunDdlAtomicityTest(pgwrapper::DdlErrorInjection inject_error);

  // TODO(Yamen): Remove this override once GH-28766 is fixed. Skipping here rather than in the
  // test bodies avoids starting the external cluster for tests that never run.
  void SetUp() override {
    GTEST_SKIP() << "Temporarily disabled until GH-28766 is fixed";
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Disable table locks to avoid issues during SuccessfulDdlAtomicityTest
    // Test enables TEST_pause_ddl_rollback which may block table locks for ddl from
    // being released. Hence blocking the following statements from failing to acquire locks.
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    pgwrapper::PgDdlAtomicityTestBase::UpdateMiniClusterOptions(options);
  }

};

Status YBDdlAtomicityBackupTest::RunDdlAtomicityTest(pgwrapper::DdlErrorInjection inject_error) {
  // Start Yb Controllers for backup/restore.
  if (UseYbController()) {
    CHECK_OK(cluster_->StartYbControllerServers());
  }

  // Setup required tables.
  auto conn = VERIFY_RESULT(Connect());
  const int num_rows = 5;
  RETURN_NOT_OK(SetupTablesForAllDdls(&conn, num_rows));

  auto client = VERIFY_RESULT(cluster_->CreateClient());

  RETURN_NOT_OK(cluster_->SetFlagOnMasters("TEST_pause_ddl_rollback", "true"));

  if (inject_error) {
    // Run one failed DDL after pausing DDL rollback.
    RETURN_NOT_OK(RunOneDdlWithErrorInjection(&conn));
  } else {
    // Run all DDLs after pausing DDL rollback.
    RETURN_NOT_OK(RunAllDdls(&conn));
  }

  // Run backup and verify that it fails because DDL rollback is paused.
  const auto kDatabase = "yugabyte";
  const auto backup_keyspace = Format("ysql.$0", kDatabase);
  const std::string backup_dir = GetTempDir("backup");
  Status s = RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace,
                               "create"}, cluster_.get());
  if (s.ok()) {
    return STATUS(IllegalState, "Backup should have failed because DDL in progress");
  }

  // Re-enable DDL rollback, wait for rollback to finish and run backup again.
  RETURN_NOT_OK(cluster_->SetFlagOnMasters("TEST_pause_ddl_rollback", "false"));

  if (inject_error) {
    RETURN_NOT_OK(WaitForDdlVerificationAfterDdlFailure(client.get(), kDatabase));
  } else {
    RETURN_NOT_OK(WaitForDdlVerificationAfterSuccessfulDdl(client.get(), kDatabase));
  }

  RETURN_NOT_OK(RunBackupCommand({"--backup_location", backup_dir, "--keyspace", backup_keyspace,
                                  "create"}, cluster_.get()));

  // Restore the backup.
  const auto restore_db = "restored_db";
  const auto restore_keyspace = Format("ysql.$0", restore_db);
  RETURN_NOT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", restore_keyspace, "restore"},
      cluster_.get()));

  // Verify that the tables in the restored database have the expected schema and data.
  auto restore_conn = VERIFY_RESULT(ConnectToDB(restore_db));

  if (inject_error) {
    RETURN_NOT_OK(VerifyAllFailingDdlsRolledBack(&restore_conn, client.get(), restore_db));
    return VerifyRowsAfterDdlErrorInjection(&restore_conn, num_rows);
  }
  RETURN_NOT_OK(VerifyAllSuccessfulDdls(&restore_conn, client.get(), restore_db));
  return VerifyRowsAfterDdlSuccess(&restore_conn, num_rows);
}

TEST_F(YBDdlAtomicityBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(SuccessfulDdlAtomicityTest)) {
  ASSERT_OK(RunDdlAtomicityTest(pgwrapper::DdlErrorInjection::kFalse));
}

TEST_F(YBDdlAtomicityBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(DdlRollbackAtomicityTest)) {
  ASSERT_OK(RunDdlAtomicityTest(pgwrapper::DdlErrorInjection::kTrue));
}

// 1. Create table
// 2. Create index on table
// 3. Insert 123 -> 456
// 4. Backup
// 5. Drop table and index.
// 5. Restore, validate 123 -> 456, index isn't restored
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYCQLKeyspaceBackupWithoutIndexes)) {
  // need to disable the test since yb controller doesn't support skipping indexes
  if (UseYbController()) {
    return;
  }
  // Create table and index.
  auto session = client_->NewSession(120s);
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(cluster_->num_tablet_servers()), client_.get(),
      &table_);

  client::TableHandle index_table;
  client::kv_table_test::CreateIndex(
      yb::client::Transactional::kFalse, 1, false, table_, client_.get(), &index_table);

  // Refresh table_ variable.
  ASSERT_OK(table_.Reopen());

  // Insert into table.
  const int32_t key = 123;
  const int32_t old_val = 456;
  ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, key, old_val));

  // Backup.
  const string& keyspace = table_.name().namespace_name();
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", keyspace, "create", "--skip_indexes"}));

  // Drop table and index.
  ASSERT_OK(client_->DeleteTable(table_.name()));
  ASSERT_FALSE(ASSERT_RESULT(client_->TableExists(table_.name())));
  ASSERT_FALSE(ASSERT_RESULT(client_->TableExists(index_table.name())));

  // Restore.
  ASSERT_OK(RunBackupCommand({"--backup_location", backup_dir, "restore"}));

  // Create new YBTableNames since the old ones' id are outdated.
  const client::YBTableName table_name(YQL_DATABASE_CQL, keyspace, table_.name().table_name());
  const client::YBTableName index_table_name(
      YQL_DATABASE_CQL, keyspace, index_table.name().table_name());

  // Refresh table variable to the one newly created by restore.
  ASSERT_OK(table_.Open(table_name, client_.get()));

  // Verify nothing changed.
  auto rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&table_, session));
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(rows[key], old_val);
  // Verify index table is not restored.
  ASSERT_FALSE(ASSERT_RESULT(client_->TableExists(index_table_name)));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestPreservingNextColumnId)) {
  const std::string backup_db_name = "backup_db";
  const std::string restore_db_name = "restored_db";
  const std::string table_name = "my_table";
  ASSERT_NO_FATALS(RunPsqlCommand(Format("CREATE DATABASE $0", backup_db_name), "CREATE DATABASE"));
  SetDbName(backup_db_name);
  {
    ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (x INT PRIMARY KEY)", table_name)));
    ASSERT_NO_FATALS(
        RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN y INT", table_name), "ALTER TABLE"));
    ASSERT_NO_FATALS(
        RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN z INT", table_name), "ALTER TABLE"));
    ASSERT_NO_FATALS(
        InsertRows(Format("INSERT INTO $0 (x, y, z) VALUES (1,2,3), (4,5,6)", table_name), 2));
    ASSERT_NO_FATALS(
        RunPsqlCommand(Format("ALTER TABLE $0 DROP COLUMN z", table_name), "ALTER TABLE"));
  }
  // Take a backup.
  const auto backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql." + backup_db_name, "create"}));
  // Restore.
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql." + restore_db_name, "restore"}));
  SetDbName(restore_db_name);  // Connecting to the second DB.
  {
    ASSERT_NO_FATALS(
        RunPsqlCommand(Format("ALTER TABLE $0 ADD COLUMN q TEXT", table_name), "ALTER TABLE"));
    ASSERT_NO_FATALS(
        InsertRows(Format("INSERT INTO $0 (x, y, q) VALUES (7,8,'foobar')", table_name), 1));
  }

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY x", table_name),
      R"#(
 x | y |   q
---+---+--------
 1 | 2 |
 4 | 5 |
 7 | 8 | foobar
(3 rows)
)#"));
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBBackupTestWithTableRewrite : public YBBackupTestWithPackedRowsAndColocation {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTestWithPackedRowsAndColocation::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_enable_reindex=true");
  }

  void SetUpTestData(const bool failedRewrite) {
    constexpr auto kRowCount = 5;
    for (auto table_name : {kTable, kTable2}) {
      // Create the table.
      ASSERT_NO_FATALS(CreateTable(
        Format("CREATE TABLE $0 (a int, b int, PRIMARY KEY (a ASC))", table_name)));
      // Insert some data.
      ASSERT_NO_FATALS(InsertRows(Format(
          "INSERT INTO $0 (a, b) VALUES (generate_series(1, $1), generate_series(1, $1))",
          table_name, kRowCount), kRowCount));
      // Create an index.
      ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX $0 ON $1 (b DESC)",
          table_name == kTable ? kIndex : "idx2", kTable)));
    }
    // Create materialized view.
    ASSERT_NO_FATALS(RunPsqlCommand(
        Format("CREATE MATERIALIZED VIEW $0 AS SELECT * FROM $1", kMaterializedView, kTable),
        "SELECT 5"));
    // Insert some more data on the materialized view's base table.
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO $0 (a, b) VALUES (6, 6)", kTable)));
    const auto setFailRewriteGuc = "SET yb_test_fail_table_rewrite_after_creation=true;";

    // Perform a rewrite operations on a table.
    ASSERT_NO_FATALS(RunPsqlCommand(Format(
        "$0 ALTER TABLE $1 ADD COLUMN c SERIAL", failedRewrite ? setFailRewriteGuc : "", kTable),
        failedRewrite ? "SET" : "ALTER TABLE"));
    // Perform a truncate operation.
    ASSERT_NO_FATALS(RunPsqlCommand(
        Format("$0 TRUNCATE TABLE $1", failedRewrite ? setFailRewriteGuc : "", kTable2),
        failedRewrite ? "SET" : "TRUNCATE TABLE"));
    // Perform a reindex operation on an index.
    ASSERT_NO_FATALS(RunPsqlCommand(
        Format("UPDATE pg_index SET indisvalid='f' WHERE indexrelid = '$0'::regclass", kIndex),
        "UPDATE 1"));
    ASSERT_NO_FATALS(RunPsqlCommand(Format(
        "$0 REINDEX INDEX $1", failedRewrite ? setFailRewriteGuc : "", kIndex),
        failedRewrite ? "SET" : "REINDEX"));
    // Refresh the materialized view.
    ASSERT_NO_FATALS(RunPsqlCommand(Format(
        "$0 REFRESH MATERIALIZED VIEW $1", failedRewrite ? setFailRewriteGuc : "",
            kMaterializedView),
        failedRewrite ? "SET" : "REFRESH MATERIALIZED VIEW"));
  }

  void BackupAndRestore() {
    // Take a backup.
    const auto backup_dir = GetTempDir("backup");
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--keyspace", "ysql." + backup_db_name, "create"}));
    // Restore.
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--keyspace", "ysql." + restore_db_name, "restore"}));
    SetDbName(restore_db_name); // Connecting to the second DB.
  }

  const std::string kTable = "t1";
  const std::string kTable2 = "t2";
  const std::string kIndex = "idx1";
  const std::string kMaterializedView = "mv";
};

INSTANTIATE_TEST_CASE_P(
    TableRewriteTests, YBBackupTestWithTableRewrite,
    ::testing::Values(
        std::make_tuple(PackedRowsEnabled::kFalse, SourceDatabaseIsColocated::kFalse),
        std::make_tuple(PackedRowsEnabled::kFalse, SourceDatabaseIsColocated::kTrue)));

// Test that backup and restore succeed after successful rewrite operations are executed
// on tables, indexes and materialized views.
TEST_P(YBBackupTestWithTableRewrite,
    YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLBackupAndRestoreAfterRewrite)) {
  SetUpTestData(false /* failedRewrite */);
  BackupAndRestore();
  // Verify that we restored everything correctly.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0", kTable),
      R"#(
         a | b | c
        ---+---+---
         1 | 1 | 1
         2 | 2 | 2
         3 | 3 | 3
         4 | 4 | 4
         5 | 5 | 5
         6 | 6 | 6
        (6 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 WHERE b = 2", kTable),
      R"#(
         a | b | c
        ---+---+---
         2 | 2 | 2
        (1 row)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", kMaterializedView),
      R"#(
         a | b
        ---+---
         1 | 1
         2 | 2
         3 | 3
         4 | 4
         5 | 5
         6 | 6
        (6 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0", kTable2),
      R"#(
         a | b
        ---+---
        (0 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 WHERE b = 2", kTable2),
      R"#(
         a | b
        ---+---
        (0 rows)
      )#"
  ));
}

// TODO(Yamen): Enable test in sasnitizers tracked by GH-29039.
// Test that backup and restore succeed after unsuccessful rewrite operations are executed
// on tables, indexes and materialized views.
TEST_P(
    YBBackupTestWithTableRewrite,
    YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLBackupAndRestoreAfterFailedRewrite)) {
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_transactional_ddl_gc", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_ddl_rollback_enabled", "false"));
  SetUpTestData(true /* failedRewrite */);

  // Verify that the orphaned DocDB tables created still exist.
  vector<client::YBTableName> tables;
  for (auto table_name : {kTable, kTable2, kIndex, kMaterializedView}) {
    ASSERT_EQ(ASSERT_RESULT(client_->ListTables(table_name)).size(), 2);
  }

  BackupAndRestore();
  // Verify that we restored everything correctly.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0", kTable),
      R"#(
         a | b
        ---+---
         1 | 1
         2 | 2
         3 | 3
         4 | 4
         5 | 5
         6 | 6
        (6 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 WHERE b = 2", kTable),
      R"#(
         a | b
        ---+---
         2 | 2
        (1 row)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", kMaterializedView),
      R"#(
         a | b
        ---+---
         1 | 1
         2 | 2
         3 | 3
         4 | 4
         5 | 5
        (5 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0", kTable2),
      R"#(
         a | b
        ---+---
         1 | 1
         2 | 2
         3 | 3
         4 | 4
         5 | 5
        (5 rows)
      )#"
  ));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 WHERE b = 2", kTable2),
      R"#(
         a | b
        ---+---
         2 | 2
        (1 row)
      )#"
  ));
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestBackupWithFailedLegacyRewrite)) {
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_enable_alter_table_rewrite", "false"));
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_transactional_ddl_gc", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_ddl_rollback_enabled", "false"));

  const auto table_name = "t1";
  // Create the table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (a int, b int)", table_name)));
  // Insert some data.
  ASSERT_NO_FATALS(InsertRows(Format(
      "INSERT INTO $0 (a, b) VALUES (generate_series(1, 5), generate_series(1, 5))", table_name),
      5));
  // Create an index.
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX idx1 ON $0 (b DESC)", table_name)));
  // Perform a failed ADD PKEY operation.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SET yb_test_fail_next_ddl = 1;"
             "ALTER TABLE $0 ADD PRIMARY KEY (a ASC)", table_name), "SET"));
  // Verify the original table and the orphaned table exist.
  ASSERT_EQ(ASSERT_RESULT(client_->ListTables(table_name)).size(), 2);

  // Verify backup/restore works correctly.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  SetDbName("yugabyte_new");
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY a", table_name),
      R"#(
         a | b
        ---+---
         1 | 1
         2 | 2
         3 | 3
         4 | 4
         5 | 5
        (5 rows)
      )#"));
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestPreservingPgEnumOids),
    YBBackupTestOneTablet) {

  // Backup only works when there is at least one table so create one.
  ASSERT_NO_FATALS(CreateTable(
      Format("CREATE TABLE gratuitous_table (a INT, b INT)", "gratuitous_table")));

  // Create some enums intermixed with filler ones then drop the fillers.
  // The filler enums will ensure the non-filler enums don't just use the default OIDs.
  ASSERT_NO_FATALS(CreateType("CREATE TYPE filler_1 AS ENUM ('A','B','C')"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE e_contact_method AS ENUM ('Email','Sms','Phone','A')"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE filler_2 AS ENUM ('A','B','C')"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE empty_enum AS ENUM ()"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE twofold AS ENUM ('A', 'B')"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TYPE filler_1", "DROP TYPE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TYPE filler_2", "DROP TYPE"));

  // Backup then restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  auto query = "SELECT oid, enumlabel FROM pg_enum ORDER BY oid ASC";
  Result<std::string> result{""};
  ASSERT_NO_FATALS(result = RunPsqlCommand(query));
  ASSERT_OK(result);
  LOG(INFO) << "***** pg_enum OIDs on namespace being backed up are: " << *result;

  SetDbName("yugabyte_new");
  ASSERT_NO_FATALS(RunPsqlCommand(query, *result));
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestPreservingPgTypeAndClassAndRelfilenodeOids),
    YBBackupTestOneTablet) {
  // Attempt to create one instance of each thing that consumes a pg_type or pg_class OID.  Also
  // create some fillers that we will drop at the end to make sure we don't just use the same
  // default OIDs by accident.

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE filler_table (a INT, b INT)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE filler_table_2 (a INT, b INT)"));

  // Creating basic tables.
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE simple_table (a INT, b INT)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE truncate_table (a INT, b INT)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE table_to_be_rewritten (a INT, b INT)"));
  // The following alters incure table rewrite, which means a new relfilenode is assigned to the
  // relation i.e., relfilenode != pg_class.oid in such a relation. Test that relfilenode is
  // preserved at restore side.
  ASSERT_NO_FATALS(RunPsqlCommand("TRUNCATE TABLE truncate_table", "TRUNCATE TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand(
    "ALTER TABLE table_to_be_rewritten ADD PRIMARY KEY (a)",
    "ALTER TABLE"));
  // Backup ignores temporary tables so no need to test.

  // Creating tables with indexes and constraints.
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE table_with_primary_key (a INT PRIMARY KEY, b INT, c INT)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE indexed_table (a INT, b INT)"));
  ASSERT_NO_FATALS(CreateIndex("CREATE INDEX simple_index ON indexed_table (a DESC)"));
  // This is a special case due to D6956, where we create the table and the primary key index
  // simultaneously.
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE table_with_index_and_constraint (k INT PRIMARY KEY, v TEXT, UNIQUE (v))"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE constrained_table (a INT, b INT)"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "ALTER TABLE constrained_table ADD CONSTRAINT equality_constraint CHECK (a = b)",
      "ALTER TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "ALTER TABLE constrained_table ADD CONSTRAINT positive_constraint CHECK (a > 0)",
      "ALTER TABLE"));
  // Another special case due to D6956; note that a separate index/OID is created for
  // htest_1 automatically.
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE htest(k1 INT, k2 TEXT, k3 INT, v1 INT, v2 TEXT, PRIMARY KEY(k1, k2)) PARTITION "
      "BY HASH (k1)"));
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE htest_1 PARTITION OF htest(k1, k2, k3, v1, v2) FOR VALUES WITH (MODULUS 2, "
      "REMAINDER 0)"));

  // Attempt to create a table with an accompanying TOAST table; this does not actually work with
  // YugabyteDB, which does not use TOAST tables.
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE table_using_toast (id SERIAL PRIMARY KEY, data TEXT)"));
  ASSERT_NO_FATALS(
      InsertOneRow("INSERT INTO table_using_toast (data) VALUES (repeat('A', 5000))"));

  // Creating sequences, both standalone and as part of a table.
  ASSERT_NO_FATALS(CreateSequence("CREATE SEQUENCE standalone_sequence"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE table_with_serial_column (key SERIAL, value TEXT)"));
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE table_with_2_serial_columns (key SERIAL, id SERIAL, value TEXT)"));
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE table_with_default_sequence ("
                  "id INTEGER PRIMARY KEY GENERATED BY DEFAULT AS IDENTITY (INCREMENT 7 START "
                  "77777),value INTEGER)"));
  ASSERT_NO_FATALS(CreateSequence("CREATE SEQUENCE sequence_created_first"));
  ASSERT_NO_FATALS(
      CreateTable("CREATE TABLE table_using_existing_sequence (id INTEGER DEFAULT "
                  "nextval('sequence_created_first'),value INTEGER)"));
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE table_with_primary_serial_key (a SERIAL PRIMARY KEY, b INT, c INT)"));

  // Creating table-like things.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE VIEW view AS SELECT a, b FROM simple_table WHERE a = b", "CREATE VIEW"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE MATERIALIZED VIEW materialized_view AS SELECT a, b FROM simple_table", "SELECT 0"));
  // Not possible to create a materialized view with a primary key directly so no D6956 special case
  // exists for materialized views.
  // The following currently produces warnings because FOREIGN DATA WRAPPER is a YSQL beta feature.
  // This doesn't matter for this test, however.
  ASSERT_NO_FATALS(
      RunPsqlCommand("CREATE FOREIGN DATA WRAPPER dummy_wrapper", "CREATE FOREIGN DATA WRAPPER"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE SERVER dummy_server FOREIGN DATA WRAPPER dummy_wrapper", "CREATE SERVER"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE FOREIGN TABLE test_foreign_table () SERVER dummy_server", "CREATE FOREIGN TABLE"));

  // Create one of each type of Postgres type not already covered.
  ASSERT_NO_FATALS(CreateType("CREATE TYPE composite_type AS (x INT, y INT)"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE twofold AS ENUM ('A', 'B')"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE date_range AS RANGE (subtype = DATE)"));
  ASSERT_NO_FATALS(CreateType("CREATE TYPE shell_type"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE DOMAIN email_address AS VARCHAR CHECK (VALUE ~ "
      "'^[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\\.[A-Za-z]{2,}$')",
      "CREATE DOMAIN"));
  // This extension creates a new base type, vector.
  ASSERT_NO_FATALS(RunPsqlCommand("CREATE EXTENSION vector", "CREATE EXTENSION"));
  // Create partitioned table and index, then perform an alter which rewrites the parent, children
  // DocDB tables for both base and index relation.
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE parent_table (id INT, created_date DATE) PARTITION BY RANGE (created_date)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE parent_table_2023 PARTITION OF parent_table"
      " FOR VALUES FROM ('2023-01-01') TO ('2023-12-31')"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE parent_table_2024 PARTITION OF parent_table"
    " FOR VALUES FROM ('2024-01-01') TO ('2024-12-31')"));
  ASSERT_NO_FATALS(CreateIndex("CREATE INDEX parent_table_idx ON parent_table (created_date ASC)"));
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE parent_table ADD PRIMARY KEY (id, created_date)",
    "ALTER TABLE"));

  // Done creating stuff, time to drop the filler objects.
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLE filler_table", "DROP TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLE filler_table_2", "DROP TABLE"));

  // Backup then restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  // Assert the pg type OIDs are the same in both databases.
  {
    auto query = "SELECT oid, typname FROM pg_type ORDER BY oid ASC";
    Result<std::string> query_result{""};
    SetDbName("yugabyte");
    ASSERT_NO_FATALS(query_result = RunPsqlCommand(query));
    ASSERT_OK(query_result);
    LOG(INFO) << "***** pg_type OIDs on namespace being backed up are: " << *query_result;
    SetDbName("yugabyte_new");
    ASSERT_NO_FATALS(RunPsqlCommand(query, *query_result));
  }

  // Assert the pg class OIDs are the same in both databases.
  {
    auto query = "SELECT oid, relfilenode, relname FROM pg_class ORDER BY oid ASC";
    Result<std::string> query_result{""};
    SetDbName("yugabyte");
    ASSERT_NO_FATALS(query_result = RunPsqlCommand(query));
    ASSERT_OK(query_result);
    LOG(INFO) << "***** pg_class OIDs on namespace being backed up are: " << *query_result;
    SetDbName("yugabyte_new");
    ASSERT_NO_FATALS(RunPsqlCommand(query, *query_result));
  }
}

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestOidsAdvancedAfterRestore),
    YBBackupTestOneTablet) {
  ASSERT_NO_FATALS(CreateTable(
      Format("CREATE TABLE my_table (a INT, b INT)", "my_table")));

  // Backup then restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  // Ensure that the DROP below will only hide the table, not delete it.
  ASSERT_OK(snapshot_util_->CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, "yugabyte_new", client::WaitSnapshot::kTrue,
      2s * kTimeMultiplier, 20h));

  SetDbName("yugabyte_new");
  ASSERT_NO_FATALS(RunPsqlCommand("DROP TABLE my_table", "DROP TABLE"));

  // At this point, if we have not advanced the normal space OID counter, then we will be attempting
  // to create a table with the same OID as the one we just dropped.  That would fail.
  ASSERT_NO_FATALS(RunPsqlCommand("CREATE TABLE my_table (a INT, b INT)", "CREATE TABLE"));
}

TEST_F(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestRenamedColumns)) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE table_1 (a INT, b INT, c INT, d INT)"));
  ASSERT_NO_FATALS(InsertRows("INSERT INTO table_1 VALUES (1, 1, 1, 1), (2, 2, 2, 2)", 2));
  ASSERT_NO_FATALS(RunPsqlCommand("CREATE TABLE table_2 AS SELECT b, d FROM table_1", "SELECT 2"));
  ASSERT_NO_FATALS(CreateIndex("CREATE INDEX index_1 ON table_1 (b, d)"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "CREATE MATERIALIZED VIEW matview AS SELECT b, d FROM table_1", "SELECT 2"));
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE table_1 RENAME COLUMN b TO b1", "ALTER TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE table_1 DROP COLUMN c", "ALTER TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE table_1 RENAME COLUMN d TO d1", "ALTER TABLE"));
  // Backup then restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));
  // Verify that the restored index has the new column names.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte_new", "index_1"));
  Synchronizer sync;
  auto table_info = std::make_shared<client::YBTableInfo>();
  ASSERT_OK(client_->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
  ASSERT_OK(sync.Wait());
  ASSERT_EQ(table_info->schema.columns()[0].name(), "b1");
  ASSERT_EQ(table_info->schema.columns()[1].name(), "d1");
  SetDbName("yugabyte_new");
  // Verify that the index works correctly.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "EXPLAIN (COSTS OFF) SELECT b1, d1 FROM table_1 WHERE b1 = 1 AND d1 = 1",
      R"#(
                      QUERY PLAN
      ------------------------------------------
       Index Only Scan using index_1 on table_1
         Index Cond: ((b1 = 1) AND (d1 = 1))
      (2 rows)

      )#"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT b1, d1 FROM table_1 WHERE b1 = 1 AND d1 = 1", R"#(
         b1 | d1
        ----+----
          1 |  1
        (1 row)
      )#"));
  // Lastly, also perform some sanity check on the other objects.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT b, d FROM table_2 ORDER BY b", R"#(
         b | d
        ---+---
         1 | 1
         2 | 2
        (2 rows)
      )#"));

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT b, d FROM matview ORDER BY b", R"#(
         b | d
        ---+---
         1 | 1
         2 | 2
        (2 rows)
      )#"));
}

TEST_F(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestPartitionedTableRewrite)) {
  // Create a partitioned table and index.
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE table_1 (a INT, b INT, c TEXT) PARTITION BY RANGE (a)"));
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE table_partition_1 PARTITION OF table_1 FOR VALUES FROM (1) TO (3)"));
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE table_partition_2 PARTITION OF table_1 FOR VALUES FROM (3) TO (6)"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE table_partition_3 PARTITION OF table_1 DEFAULT"));
  ASSERT_NO_FATALS(RunPsqlCommand("CREATE INDEX index_1 ON table_1 (b)", "CREATE INDEX"));
  // Insert some data.
  ASSERT_NO_FATALS(InsertRows("INSERT INTO table_1 (a, b, c) VALUES"
      "(generate_series(1, 6), generate_series(1, 6), 'test')", 6));
  // Perform some rewrite operations.
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE table_1 ADD PRIMARY KEY (a)", "ALTER TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "ALTER TABLE table_1 ALTER COLUMN c TYPE int USING LENGTH(c)", "ALTER TABLE"));
  // Perform some failed rewrite operations.
  ASSERT_NO_FATALS(RunPsqlCommand("SET yb_test_fail_table_rewrite_after_creation = true;"
      "ALTER TABLE table_1 ADD COLUMN d SERIAL", "SET"));
  ASSERT_NO_FATALS(RunPsqlCommand("SET yb_test_fail_next_ddl = 1;"
      "ALTER TABLE table_1 DROP CONSTRAINT table_1_pkey", "SET"));
  // Backup then restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));
  // Verify that the partitioned table and index were restored correctly.
  SetDbName("yugabyte_new");
  ASSERT_NO_FATALS(RunPsqlCommand(
      "EXPLAIN (COSTS OFF) SELECT a FROM table_1 WHERE b = 1", R"#(
                                   QUERY PLAN
      -------------------------------------------------------------------------------
       Append
         ->  Index Scan using table_partition_1_b_idx on table_partition_1 table_1_1
               Index Cond: (b = 1)
         ->  Index Scan using table_partition_2_b_idx on table_partition_2 table_1_2
               Index Cond: (b = 1)
         ->  Index Scan using table_partition_3_b_idx on table_partition_3 table_1_3
               Index Cond: (b = 1)
      (7 rows)
      )#"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT a FROM table_1 WHERE b = 1", R"#(
         a
        ---
         1
        (1 row)
      )#"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * FROM table_1 ORDER BY a", R"#(
         a | b | c
        ---+---+---
         1 | 1 | 4
         2 | 2 | 4
         3 | 3 | 4
         4 | 4 | 4
         5 | 5 | 4
         6 | 6 | 4
        (6 rows)
      )#"));
}

TEST_F(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestRenamedUniqueConstraint)) {
    // Create a table with a unique constraint and rename the constraint.
    ASSERT_NO_FATALS(CreateTable("CREATE TABLE table_1 (a INT, b INT)"));
    ASSERT_NO_FATALS(CreateIndex("CREATE UNIQUE INDEX index_1 ON table_1 (a)"));
    ASSERT_NO_FATALS(RunPsqlCommand(
        "ALTER TABLE table_1 ADD CONSTRAINT unique_1 UNIQUE USING INDEX index_1", "ALTER TABLE"));
    ASSERT_NO_FATALS(RunPsqlCommand(
        "ALTER TABLE table_1 RENAME CONSTRAINT unique_1 TO unique_2", "ALTER TABLE"));
    ASSERT_NO_FATALS(RunPsqlCommand("INSERT INTO table_1 (a, b) VALUES (1, 1)", "INSERT 0 1"));
    // Verify that backup/restore works.
    const string backup_dir = GetTempDir("backup");
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
    ASSERT_OK(RunBackupCommand(
        {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));
    // Verify that the unique constraint works.
    SetDbName("yugabyte_new");
    ASSERT_NO_FATALS(RunPsqlCommand("INSERT INTO table_1 (a, b) VALUES (1, 2)",
        "duplicate key value violates unique constraint", TuplesOnly::kFalse,
        CheckErrorString::kTrue));
}

class YBBackupTestAutoAnalyze : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=true");
    options->extra_tserver_flags.push_back("--ysql_node_level_mutation_reporting_interval_ms=10");
    options->extra_tserver_flags.push_back("--ysql_cluster_level_mutation_persist_interval_ms=10");
    AppendCsvFlagValue(options->extra_tserver_flags, "allowed_preview_flags_csv",
                       "ysql_enable_auto_analyze");
  }
};

TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestAutoAnalyzeEnabledDuringRestore),
    YBBackupTestAutoAnalyze) {
  ASSERT_OK(cluster_->SetFlagOnTServers("vmodule", "pg_auto_analyze_service=5"));
  const int num_tables = 20;
  auto wait_for_analyze = [](pgwrapper::PGConn& conn, int table_idx) {
    return WaitFor(
        [&]() -> Result<bool> {
          return VERIFY_RESULT(conn.FetchRow<float>(Format(
              "SELECT reltuples FROM pg_class WHERE relname = 'tbl_$0'", table_idx))) == 3;
        }, 30s * kTimeMultiplier, Format("Waiting for auto analyze of tbl_$0", table_idx));
  };
  for (int i = 0; i < num_tables; ++i) {
    ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE tbl_$0(a INT)", i)));
    ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO tbl_$0 VALUES (1), (2), (3)", i), 3));
  }

  // Set auto analyze threshold to a small number to make auto analyze service
  // run ANALYZEs aggressively.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_auto_analyze_threshold", "1"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_auto_analyze_scale_factor", "0.1"));

  // Verify that the auto analyze service is running.
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB("yugabyte"));
    ASSERT_OK(wait_for_analyze(conn, 0));
  }

  // Backup and restore to a new database.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.db2", "restore"}));

  // Verify that the auto analyze service is still enabled and works correctly after restore.
  SetDbName("db2");
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE tbl_$0(a INT)", num_tables)));
  ASSERT_NO_FATALS(InsertRows(Format("INSERT INTO tbl_$0 VALUES (1), (2), (3)", num_tables), 3));
  // The service may first spend seconds analyzing db2's catalog tables modified by the restore.
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB("db2"));
  ASSERT_OK(wait_for_analyze(conn, num_tables));
}

// Starts each base table with a single hash tablet so that we can drive
// deterministic manual tablet splits, and disables auto-splitting so that the
// only splits that happen during the test are the ones we trigger explicitly.
class YBBackupTestVectorIndexOneTablet : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--enable_automatic_tablet_splitting=false");
    options->extra_tserver_flags.push_back("--ysql_num_tablets=1");
    options->extra_tserver_flags.push_back("--ycql_num_tablets=1");
  }

  string default_db_ = "yugabyte";
};

// While doing a restore the import snapshot meta handler might have to repartition a table. If this
// table has a vector index, ImportSnapshotMeta must update the list of tablets of each child vector
// index, and not just the indexed table. This test verifies this case.
TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(VectorIndexBackupRestoreWithSplitAndDdl),
    YBBackupTestVectorIndexOneTablet) {
  if (!UseYbController()) {
    GTEST_SKIP() << "yb_backup.py does not support vector indexes for this scenario.";
  }

  const std::string kTableName = "test_tbl";
  const std::string kIndexName = "vec_idx";
  constexpr int kNumRows = 200;
  const std::string kQueryVector = "[1, 2, 3]";
  constexpr int kTopK = 5;
  const std::string kSourceDB = "yugabyte";
  const std::string kTargetDB = "restored_db";

  // Step 1: Create table DDLs and populate rows.
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kSourceDB));
    ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS vector"));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (id int PRIMARY KEY, vec vector(3), label text)", kTableName));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 USING ybhnsw (vec vector_l2_ops)", kIndexName, kTableName));

    for (int i = 1; i <= kNumRows; ++i) {
      ASSERT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 VALUES ($1, '[$1, $2, $3]', 'label_$1')",
          kTableName, i, i + 1, i + 2));
    }

    // Sanity-check the vector index returns rows pre-backup.
    auto pre_result = ASSERT_RESULT(conn.FetchAllAsString(
        Format("SELECT id FROM $0 ORDER BY vec <-> '$1' LIMIT $2",
               kTableName, kQueryVector, kTopK)));
    LOG(INFO) << "Pre-backup vector query result: " << pre_result;
    ASSERT_FALSE(pre_result.empty());
  }

  // Step 2: Flush and manually split the base table twice so that
  // it ends up with three tablets whose partition boundaries do NOT match the
  // master's default 3-way uniform split. The first split divides the lone
  // initial tablet in half (boundary near 0x8000); the second split divides
  // the lower half again (boundary near 0x4000), producing a 3-tablet layout
  // at roughly [, 0x4000), [0x4000, 0x8000), [0x8000, ). The default 3-way
  // uniform layout would be [, 0x5555), [0x5555, 0xAAAA), [0xAAAA, ), so the
  // import-time partition comparison will mismatch and RepartitionTable will
  // run on restore.
  ASSERT_OK(cluster_->WaitForAllIntentsApplied(10s));
  auto table_id = ASSERT_RESULT(GetTableId(kTableName, "pre-split"));
  auto index_id = ASSERT_RESULT(GetTableId(kIndexName, "pre-split"));
  // YSQL doesn't support FlushTables with add_indexes=true (catalog_manager
  // rejects "Getting indexes for YSQL table is not supported"); flush the
  // base table and the vector index separately instead.
  ASSERT_OK(client_->FlushTables({table_id}));
  ASSERT_OK(client_->FlushTables({index_id}));

  auto tablets =
      ASSERT_RESULT(test_admin_client_->GetTabletLocations(kSourceDB, kTableName));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 1);

  // First split: 1 -> 2 tablets.
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      kSourceDB, kTableName, /* wait_for_parent_deletion = */ true,
      tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(kSourceDB, kTableName));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 2);

  // Pick the tablet with the lowest partition_key_start to split next so that
  // the resulting boundaries are deterministic regardless of the order in
  // which GetTabletLocations returns tablets.
  std::sort(tablets.begin(), tablets.end(),
            [](const auto& a, const auto& b) {
              return a.partition().partition_key_start() <
                     b.partition().partition_key_start();
            });

  // Second split on the lower half: 2 -> 3 tablets with non-uniform boundaries.
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      kSourceDB, kTableName, /* wait_for_parent_deletion = */ true,
      tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(kSourceDB, kTableName));
  LogTabletsInfo(tablets);
  ASSERT_EQ(tablets.size(), 3);

  // Step 3: Create backup of the database.
  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace",
       Format("ysql.$0", kSourceDB), "create"}));

  // Step 4: Restore the database from the backup.
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace",
       Format("ysql.$0", kTargetDB), "restore"}));

  auto restored_db_conn = ASSERT_RESULT(cluster_->ConnectToDB(kTargetDB));
  // Step 5: Verify db and tables are present.
  ASSERT_EQ(
      ASSERT_RESULT(restored_db_conn.FetchRow<int64_t>(Format(
          "SELECT count(*) FROM pg_class WHERE relname = '$0' AND relkind = 'r'", kTableName))),
      1);

  // Step 6a: Row counts match what was backed up.
  ASSERT_EQ(
      ASSERT_RESULT(
          restored_db_conn.FetchRow<int64_t>(Format("SELECT COUNT(*) FROM $0", kTableName))),
      kNumRows);

  // Step 6b: Schema matches what was backed up (id, vec, label).
  auto column_names = ASSERT_RESULT(restored_db_conn.FetchRows<std::string>(Format(
      "SELECT column_name FROM information_schema.columns "
      "WHERE table_name = '$0' ORDER BY ordinal_position",
      kTableName)));
  EXPECT_THAT(column_names, testing::UnorderedElementsAre("id", "vec", "label"));

  // Step 6c: Vector index queries should still work after restore.
  auto post_result = ASSERT_RESULT(restored_db_conn.FetchRows<std::string>(Format(
      "SELECT label FROM $0 ORDER BY vec <-> '$1' LIMIT $2", kTableName, kQueryVector, kTopK)));
  ASSERT_FALSE(post_result.empty()) << "Vector index query returned no rows after restore";
  ASSERT_EQ(post_result.size(), kTopK)
      << "Expected " << kTopK << " rows from vector index query, got: " << post_result.size();
}

namespace {

enum class VectorIndexColocationScenario {
  kNonColocatedTable,
  kColocatedTable,
  kNonColocatedTableInColocatedDb,
};

Result<Oid> FetchIndexColocationId(pgwrapper::PGConn& conn, std::string_view index_name) {
  return conn.FetchRow<pgwrapper::PGOid>(Format(
      "SELECT props.colocation_id FROM pg_class c, yb_table_properties(c.oid) props "
      "WHERE c.relname = '$0' AND c.relkind = 'i'",
      index_name));
}

std::string VectorIndexColocationScenarioName(VectorIndexColocationScenario scenario) {
  switch (scenario) {
    case VectorIndexColocationScenario::kNonColocatedTable:
      return "NonColocatedTable";
    case VectorIndexColocationScenario::kColocatedTable:
      return "ColocatedTable";
    case VectorIndexColocationScenario::kNonColocatedTableInColocatedDb:
      return "NonColocatedTableInColocatedDb";
  }
  return "Unknown";
}

}  // namespace

class YBBackupTestVectorIndexColocationId
    : public YBBackupTest,
      public ::testing::WithParamInterface<VectorIndexColocationScenario> {
 protected:
  std::string GetSourceDBName() {
    if (GetParam() == VectorIndexColocationScenario::kNonColocatedTable) {
      return "yugabyte";
    } else {
      return "test_db";
    }
  }

  Status InitializeSourceDB() {
    auto scenario = GetParam();
    if (scenario == VectorIndexColocationScenario::kColocatedTable ||
        scenario == VectorIndexColocationScenario::kNonColocatedTableInColocatedDb) {
      auto base_conn = VERIFY_RESULT(cluster_->ConnectToDB());
      return base_conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION=TRUE", GetSourceDBName());
    }
    return Status::OK();
  }

  Status CreateTable(pgwrapper::PGConn& conn, std::string_view table_name) {
    auto scenario = GetParam();
    switch (scenario) {
      case VectorIndexColocationScenario::kNonColocatedTable:
      case VectorIndexColocationScenario::kColocatedTable:
        RETURN_NOT_OK(
            conn.ExecuteFormat("CREATE TABLE $0 (id int PRIMARY KEY, vec vector(3))", table_name));
        break;
      case VectorIndexColocationScenario::kNonColocatedTableInColocatedDb:
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE TABLE $0 (id int PRIMARY KEY, vec vector(3)) WITH (colocation = false)",
            table_name));
        break;
    }
    return Status::OK();
  }
};

TEST_P(
    YBBackupTestVectorIndexColocationId,
    YB_DISABLE_TEST_IN_SANITIZERS(BackupRestorePreservesVectorIndexColocationId)) {
  if (!UseYbController()) {
    GTEST_SKIP() << "yb_backup.py does not support vector indexes for this scenario.";
  }

  constexpr std::string_view kTableName{"test_tbl"};
  constexpr std::string_view kIndexName{"vec_idx"};
  const auto kSourceDb = GetSourceDBName();
  const auto kRestoreDb = kSourceDb + "_restored";

  ASSERT_OK(InitializeSourceDB());

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kSourceDb));
  ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS vector"));
  ASSERT_OK(CreateTable(conn, kTableName));

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE INDEX $0 ON $1 USING ybhnsw (vec vector_l2_ops)", kIndexName, kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, '[1.0, 0.5, 0.25]')", kTableName));

  const auto original_colocation_id = ASSERT_RESULT(FetchIndexColocationId(conn, kIndexName));
  ASSERT_NE(original_colocation_id, static_cast<Oid>(0))
      << "Vector index should have a non-zero colocation id";

  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", kSourceDb), "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", kRestoreDb), "restore"}));

  auto restored_conn = ASSERT_RESULT(cluster_->ConnectToDB(kRestoreDb));
  const auto restored_colocation_id =
      ASSERT_RESULT(FetchIndexColocationId(restored_conn, kIndexName));
  ASSERT_EQ(original_colocation_id, restored_colocation_id);
}

INSTANTIATE_TEST_SUITE_P(
    VectorIndexColocationScenarios, YBBackupTestVectorIndexColocationId,
    ::testing::Values(
        VectorIndexColocationScenario::kNonColocatedTable,
        VectorIndexColocationScenario::kColocatedTable,
        VectorIndexColocationScenario::kNonColocatedTableInColocatedDb),
    [](const testing::TestParamInfo<VectorIndexColocationScenario>& info) {
      return VectorIndexColocationScenarioName(info.param);
    });

TEST_F_EX(
    YBBackupTest,
    YB_DISABLE_TEST_IN_SANITIZERS(YBCBackupRestoreColocatedTablespaceVectorIndex),
    YBBackupTestColocatedTablesWithTablespaces) {
  if (!UseYbController()) {
    GTEST_SKIP() << "Test requires YBC.";
  }

  const std::string_view kBackupDbName{"backup_db"};
  const std::string_view kRestoreDbName{"restore_db"};

  const std::string placement_info_1 = R"#(
    '{
      "num_replicas" : 1,
      "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack1",
            "min_num_replicas" : 1
          }
      ]
    }'
  )#";

  {
    auto admin_conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(admin_conn.ExecuteFormat(
        "CREATE TABLESPACE tsp1 WITH (replica_placement=$0)", placement_info_1));
    ASSERT_OK(admin_conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION=TRUE", kBackupDbName));
  }

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kBackupDbName));
  ASSERT_OK(conn.Execute("CREATE EXTENSION vector"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, name TEXT, embedding vector(3)) TABLESPACE tsp1"));
  ASSERT_OK(conn.Execute(
      "CREATE INDEX t1_vec_idx ON t1 USING ybhnsw (embedding vector_l2_ops)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t1 SELECT g, 'row' || g, "
      "ARRAY[random(), random(), random()]::vector FROM generate_series(1, 50) g"));

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(
          "SELECT count(*) FROM pg_yb_tablegroup WHERE grpname LIKE 'colocation_%'")),
      1);

  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace",
       Format("ysql.$0", kBackupDbName), "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--use_tablespaces", "--keyspace",
       Format("ysql.$0", kRestoreDbName), "restore"}));

  auto restore_conn = ASSERT_RESULT(cluster_->ConnectToDB(kRestoreDbName));
  ASSERT_EQ(ASSERT_RESULT(restore_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t1")), 50);
  ASSERT_EQ(
      ASSERT_RESULT(restore_conn.FetchRow<int64_t>(
          "SELECT count(*) FROM pg_yb_tablegroup WHERE grpname LIKE 'colocation_%'")),
      1);

  auto nearest_id = ASSERT_RESULT(restore_conn.FetchRow<int32_t>(
      "SELECT id FROM t1 ORDER BY embedding <-> '[0.1,0.2,0.3]' LIMIT 1"));
  ASSERT_GE(nearest_id, 1);
  ASSERT_LE(nearest_id, 50);
}

TEST_F(
    YBBackupTest,
    YB_DISABLE_TEST_IN_SANITIZERS(ColocatedDatabaseNonColocatedTableWithVectorIndex)) {
  if (!UseYbController()) {
    GTEST_SKIP()
        << "yb_backup.py does not support vector indexes when mixed with colocated databases.";
  }
  constexpr std::string_view db_name{"test_colo_db"};
  constexpr std::string_view table_name{"test_tbl"};
  {
    auto base_conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(base_conn.ExecuteFormat("CREATE DATABASE $0 with COLOCATION=TRUE", db_name));
  }
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db_name));
  ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS vector"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0(id int PRIMARY KEY, vec vector(3)) with (colocation = false)", table_name));
  ASSERT_OK(
      conn.ExecuteFormat("CREATE INDEX idx on $0 using ybhnsw (vec vector_l2_ops)", table_name));
  // Took these queries from pg_vector_index-test.cc.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, '[1.0, 0.5, 0.25]')", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, '[0.125, 0.375, 0.25]')", table_name));
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
      Format("SELECT * FROM $0 ORDER BY vec <-> '[1.0, 0.4, 0.3]'", table_name)));
  ASSERT_EQ(result, "1, [1, 0.5, 0.25]; 2, [0.125, 0.375, 0.25]");

  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", db_name), "create"}));
  const std::string restored_db_name{"restored_test_colo_db"};
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restored_db_name),
       "restore"}));
  auto restored_conn = ASSERT_RESULT(cluster_->ConnectToDB(restored_db_name));
  ASSERT_EQ(
      ASSERT_RESULT(restored_conn.FetchAllAsString(
          Format("SELECT * FROM $0 ORDER BY vec <-> '[1.0, 0.4, 0.3]'", table_name))),
      "1, [1, 0.5, 0.25]; 2, [0.125, 0.375, 0.25]");
}

class YBBackupTestPgDuckdb : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    AppendFlagToAllowedPreviewFlagsCsv(options->extra_tserver_flags, "ysql_yb_enable_pg_duckdb");
    options->extra_tserver_flags.push_back("--ysql_yb_enable_pg_duckdb=true");
  }
};

// The restore replays pg_duckdb's members one by one and creates the secret's FOREIGN SERVER
// before any extension sequence. The server's validator opens a DuckDB connection, which must not
// depend on duckdb.extensions_table_seq existing yet.
TEST_F_EX(
    YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(PgDuckdbSecretRestore), YBBackupTestPgDuckdb) {
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
  ASSERT_OK(conn.Execute("CREATE EXTENSION pg_duckdb"));
  ASSERT_OK(conn.Fetch(
      "SELECT duckdb.create_simple_secret(type := 'S3', key_id := 'k', secret := 's', "
      "region := 'us-west-2')"));

  const std::string kServerQuery =
      "SELECT s.srvname, s.srvtype, s.srvoptions::text, m.umuser::regrole::text, "
      "m.umoptions::text FROM pg_foreign_server s "
      "JOIN pg_user_mapping m ON m.umserver = s.oid ORDER BY 1";
  const auto expected = ASSERT_RESULT(conn.FetchAllAsString(kServerQuery));
  ASSERT_STR_CONTAINS(expected, "simple_s3_secret");

  const std::string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  const std::string restored_db_name{"restored_pgd_db"};
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restored_db_name),
       "restore"}));

  auto restored_conn = ASSERT_RESULT(cluster_->ConnectToDB(restored_db_name));
  ASSERT_EQ(ASSERT_RESULT(restored_conn.FetchAllAsString(kServerQuery)), expected);
}

}  // namespace tools
}  // namespace yb
