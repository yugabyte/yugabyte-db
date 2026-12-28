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

#include "yb/common/wire_protocol-test-util.h"

#include "yb/client/client-test-util.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_info.h"
#include "yb/client/ql-dml-test-base.h"

#include "yb/master/master_client.pb.h"

#include "yb/tools/tools_test_utils.h"
#include "yb/tools/yb-backup/yb-backup-test_base.h"

#include "yb/rpc/rpc_controller.h"
#include "yb/util/test_util.h"

using namespace std::literals;

namespace yb {
namespace tools {

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYCQLKeyspaceBackup)) {
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(3), client_.get(), &table_);
  const string& keyspace = table_.name().namespace_name();

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", keyspace, "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "new_" + keyspace, "restore"}));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// Exercise the CatalogManager::ImportTableEntry first code path where namespace ids and table ids
// match.
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYEDISBackup)) {
  // Need to disable the test when using yb controller since it doesn't support yedis backups
  if (!UseYbController()) {
    DoTestYEDISBackup(helpers::TableOp::kKeepTable);
  }
}

// Exercise the CatalogManager::ImportTableEntry second code path where, instead, table names match.
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYEDISBackupWithDropTable)) {
  // Need to disable the test when using yb controller since it doesn't support yedis backups
  if (!UseYbController()) {
    DoTestYEDISBackup(helpers::TableOp::kDropTable);
  }
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLBackupWithEnum)) {
  ASSERT_NO_FATALS(CreateType("CREATE TYPE e_t as ENUM ('foo', 'bar', 'cab')"));
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v e_t)"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (100, 'foo')"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (101, 'bar')"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (102, 'cab')"));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (999, 'foo')"));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  SetDbName("yugabyte_new"); // Connecting to the second DB from the moment.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl ORDER BY k",
      R"#(
          k  |  v
        -----+-----
         100 | foo
         101 | bar
         102 | cab
        (3 rows)
      )#"
  ));
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLPgBasedBackup)) {
  DoTestYSQLRestoreBackup();
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLKeyspaceBackup)) {
  DoTestYSQLKeyspaceBackup();
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLMultiSchemaKeyspaceBackup)) {
  DoTestYSQLMultiSchemaKeyspaceBackup();
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}


TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRestoreBackupToNewKeyspace)) {
  // Test hash-table.
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE hashtbl(k INT PRIMARY KEY, v TEXT)"));
  // Test single shard range-table.
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE rangetbl(k INT, PRIMARY KEY(k ASC))"));
  // Test table containing serial column.
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE serialtbl(k SERIAL PRIMARY KEY, v TEXT)"));

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE vendors(v_code INT PRIMARY KEY, v_name TEXT)"));
  // Test Index.
  ASSERT_NO_FATALS(CreateIndex("CREATE UNIQUE INDEX ON vendors(v_name)"));
  // Test View.
  ASSERT_NO_FATALS(CreateView("CREATE VIEW vendors_view AS "
                              "SELECT * FROM vendors WHERE v_name = 'foo'"));
  // Test stored procedure.
  ASSERT_NO_FATALS(CreateProcedure(
      "CREATE PROCEDURE proc(n INT) LANGUAGE PLPGSQL AS $$ DECLARE c INT := 0; BEGIN WHILE c < n "
      "LOOP c := c + 1; INSERT INTO vendors (v_code) VALUES(c + 10); END LOOP; END; $$"));

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE items(i_code INT, i_name TEXT, "
                               "price numeric(10,2), PRIMARY KEY(i_code, i_name))"));
  // Test Foreign Key for 1 column and for 2 columns.
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE orders(o_no INT PRIMARY KEY, o_date date, "
                               "v_code INT REFERENCES vendors, i_code INT, i_name TEXT, "
                               "FOREIGN KEY(i_code, i_name) REFERENCES items(i_code, i_name))"));

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT schemaname, indexname FROM pg_indexes WHERE tablename = 'vendors'",
      R"#(
         schemaname |     indexname
        ------------+--------------------
         public     | vendors_pkey
         public     | vendors_v_name_idx
        (2 rows)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d vendors_view",
      R"#(
                       View "public.vendors_view"
         Column |  Type   | Collation | Nullable | Default
        --------+---------+-----------+----------+---------
         v_code | integer |           |          |
         v_name | text    |           |          |
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d orders",
      R"#(
                       Table "public.orders"
         Column |  Type   | Collation | Nullable | Default
        --------+---------+-----------+----------+---------
         o_no   | integer |           | not null |
         o_date | date    |           |          |
         v_code | integer |           |          |
         i_code | integer |           |          |
         i_name | text    |           |          |
        Indexes:
            "orders_pkey" PRIMARY KEY, lsm (o_no HASH)
        Foreign-key constraints:
            "orders_i_code_i_name_fkey" FOREIGN KEY (i_code, i_name) REFERENCES items(i_code, )#"
      "i_name)"
      R"#(
            "orders_v_code_fkey" FOREIGN KEY (v_code) REFERENCES vendors(v_code)
      )#"
  ));

  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO vendors (v_code, v_name) VALUES (100, 'foo')"));

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO vendors (v_code, v_name) VALUES (200, 'bar')"));

  // Restore into new "ysql.yugabyte2" YSQL DB.
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte2", "restore"}));

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT v_code, v_name FROM vendors ORDER BY v_code",
      R"#(
         v_code | v_name
        --------+--------
            100 | foo
            200 | bar
        (2 rows)
      )#"
  ));

  SetDbName("yugabyte2"); // Connecting to the second DB from the moment.

  // Check the tables.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\dt",
      R"#(
                   List of tables
        Schema |   Name    | Type  |  Owner
       --------+-----------+-------+----------
        public | hashtbl   | table | yugabyte
        public | items     | table | yugabyte
        public | orders    | table | yugabyte
        public | rangetbl  | table | yugabyte
        public | serialtbl | table | yugabyte
        public | vendors   | table | yugabyte
       (6 rows)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d rangetbl",
      R"#(
                     Table "public.rangetbl"
        Column |  Type   | Collation | Nullable | Default
       --------+---------+-----------+----------+---------
        k      | integer |           | not null |
       Indexes:
           "rangetbl_pkey" PRIMARY KEY, lsm (k ASC)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d serialtbl",
      R"#(
                                   Table "public.serialtbl"
        Column |  Type   | Collation | Nullable |               Default
       --------+---------+-----------+----------+--------------------------------------
        k      | integer |           | not null | nextval('serialtbl_k_seq'::regclass)
        v      | text    |           |          |
       Indexes:
           "serialtbl_pkey" PRIMARY KEY, lsm (k HASH)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d vendors",
      R"#(
                     Table "public.vendors"
        Column |  Type   | Collation | Nullable | Default
       --------+---------+-----------+----------+---------
        v_code | integer |           | not null |
        v_name | text    |           |          |
       Indexes:
           "vendors_pkey" PRIMARY KEY, lsm (v_code HASH)
           "vendors_v_name_idx" UNIQUE, lsm (v_name HASH)
       Referenced by:
      )#"
      "     TABLE \"orders\" CONSTRAINT \"orders_v_code_fkey\" FOREIGN KEY (v_code) "
      "REFERENCES vendors(v_code)"
  ));
  // Check the table data.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT v_code, v_name FROM vendors ORDER BY v_code",
      R"#(
         v_code | v_name
        --------+--------
            100 | foo
        (1 row)
      )#"
  ));
  // Check the index data.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT schemaname, indexname FROM pg_indexes WHERE tablename = 'vendors'",
      R"#(
         schemaname |     indexname
        ------------+--------------------
         public     | vendors_pkey
         public     | vendors_v_name_idx
        (2 rows)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "EXPLAIN (COSTS OFF) SELECT v_name FROM vendors WHERE v_name = 'foo'",
      R"#(
                               QUERY PLAN
        -----------------------------------------------------
         Index Only Scan using vendors_v_name_idx on vendors
           Index Cond: (v_name = 'foo'::text)
        (2 rows)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT v_name FROM vendors WHERE v_name = 'foo'",
      R"#(
         v_name
        --------
         foo
        (1 row)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "EXPLAIN (COSTS OFF) SELECT * FROM vendors WHERE v_name = 'foo'",
      R"#(
                          QUERY PLAN
        ------------------------------------------------
         Index Scan using vendors_v_name_idx on vendors
           Index Cond: (v_name = 'foo'::text)
        (2 rows)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * FROM vendors WHERE v_name = 'foo'",
      R"#(
         v_code | v_name
        --------+--------
            100 | foo
        (1 row)
      )#"
  ));
  // Check the view.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d vendors_view",
      R"#(
                       View "public.vendors_view"
         Column |  Type   | Collation | Nullable | Default
        --------+---------+-----------+----------+---------
         v_code | integer |           |          |
         v_name | text    |           |          |
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * FROM vendors_view",
      R"#(
         v_code | v_name
        --------+--------
            100 | foo
        (1 row)
      )#"
  ));
  // Check the foreign keys.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d orders",
      R"#(
                       Table "public.orders"
         Column |  Type   | Collation | Nullable | Default
        --------+---------+-----------+----------+---------
         o_no   | integer |           | not null |
         o_date | date    |           |          |
         v_code | integer |           |          |
         i_code | integer |           |          |
         i_name | text    |           |          |
        Indexes:
            "orders_pkey" PRIMARY KEY, lsm (o_no HASH)
        Foreign-key constraints:
            "orders_i_code_i_name_fkey" FOREIGN KEY (i_code, i_name) REFERENCES items(i_code, )#"
      "i_name)"
      R"#(
            "orders_v_code_fkey" FOREIGN KEY (v_code) REFERENCES vendors(v_code)
      )#"
  ));
  // Check the stored procedure.
  ASSERT_NO_FATALS(Call("CALL proc(3)"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT v_code, v_name FROM vendors ORDER BY v_code",
      R"#(
         v_code | v_name
        --------+--------
             11 |
             12 |
             13 |
            100 | foo
        (4 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYBBackupWrongUsage)) {
  // need to disable yb_backup.py specific test for yb controller
  if (UseYbController()) {
    return;
  }
  client::kv_table_test::CreateTable(
      client::Transactional::kTrue, CalcNumTablets(3), client_.get(), &table_);
  const string& keyspace = table_.name().namespace_name();
  const string& table = table_.name().table_name();
  const string backup_dir = GetTempDir("backup");

  // No 'create' or 'restore' argument.
  ASSERT_NOK(RunBackupCommand({}));

  // No '--keyspace' argument.
  ASSERT_NOK(RunBackupCommand({"--backup_location", backup_dir, "create"}));
  ASSERT_NOK(RunBackupCommand({"--backup_location", backup_dir, "--table", table, "create"}));

  ASSERT_OK(RunBackupCommand({"--backup_location", backup_dir, "--keyspace", keyspace, "create"}));

  // No '--keyspace' argument, but there is '--table'.
  ASSERT_NOK(RunBackupCommand(
      {"--backup_location", backup_dir, "--table", "new_" + table, "restore"}));

  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand({"--backup_location", backup_dir, "restore"}));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYCQLBackupWithDefinedPartitions)) {
  const int kNumPartitions = 3;

  const client::YBTableName kTableName(YQL_DATABASE_CQL, "my_keyspace", "test-table");

  ASSERT_OK(client_->CreateNamespaceIfNotExists(kTableName.namespace_name(),
                                                kTableName.namespace_type()));
  std::unique_ptr<client::YBTableCreator> table_creator(client_->NewTableCreator());
  client::YBSchema client_schema(client::YBSchemaFromSchema(yb::GetSimpleTestSchema()));

  // Allocate the partitions.
  dockv::Partition partitions[kNumPartitions];
  const uint16_t max_interval = dockv::PartitionSchema::kMaxPartitionKey;
  const string key1 = dockv::PartitionSchema::EncodeMultiColumnHashValue(max_interval / 10);
  const string key2 = dockv::PartitionSchema::EncodeMultiColumnHashValue(max_interval * 3 / 4);

  partitions[0].set_partition_key_end(key1);
  partitions[1].set_partition_key_start(key1);
  partitions[1].set_partition_key_end(key2);
  partitions[2].set_partition_key_start(key2);

  // create a table
  ASSERT_OK(table_creator->table_name(kTableName)
                .schema(&client_schema)
                .num_tablets(kNumPartitions)
                .add_partition(partitions[0])
                .add_partition(partitions[1])
                .add_partition(partitions[2])
                .Create());

  const string& keyspace = kTableName.namespace_name();
  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", keyspace, "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "new_" + keyspace, "restore"}));

  const client::YBTableName kNewTableName(YQL_DATABASE_CQL, "new_my_keyspace", "test-table");
  google::protobuf::RepeatedPtrField<yb::master::TabletLocationsPB> tablets;
  ASSERT_OK(client_->GetTablets(
      kNewTableName,
      -1,
      &tablets,
      /* partition_list_version =*/ nullptr,
      RequireTabletsRunning::kFalse));
  for (int i = 0 ; i < kNumPartitions; ++i) {
    dockv::Partition p;
    dockv::Partition::FromPB(tablets[i].partition(), &p);
    ASSERT_TRUE(partitions[i].BoundsEqualToPartition(p));
  }
}

// Test backup/restore on table with UNIQUE constraint where the unique constraint is originally
// range partitioned to multiple tablets. When creating the constraint, split to 3 tablets at custom
// split points. When restoring, ysql_dump is not able to express the splits, so it will create the
// constraint as 1 hash tablet. Restore should restore the unique constraint index as 3 tablets
// since the tablet snapshot files are already split into 3 tablets.
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRangeSplitConstraint)) {
  const string table_name = "mytbl";
  const string index_name = "myidx";

  // Create table with unique constraint where the unique constraint is custom range partitioned.
  ASSERT_NO_FATALS(CreateTable(
      Format("CREATE TABLE $0 (k SERIAL PRIMARY KEY, v TEXT)", table_name)));
  ASSERT_NO_FATALS(CreateIndex(
      Format("CREATE UNIQUE INDEX $0 ON $1 (v ASC) SPLIT AT VALUES (('foo'), ('qux'))",
             index_name, table_name)));

  // Commenting out the ALTER .. ADD UNIQUE constraint case as this case is not supported.
  // Vanilla Postgres disallows adding indexes with non-default (DESC) sort option as constraints.
  // In YB we have added HASH and changed default (for first column) from ASC to HASH.
  //
  // See #11583 for details -- we should revisit this test after that is fixed.
  /*
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("ALTER TABLE $0 ADD UNIQUE USING INDEX $1", table_name, index_name),
      "ALTER TABLE"));
  */

  // Write data in each partition of the index.
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 (v) VALUES ('tar'), ('bar'), ('jar')", table_name), 3));
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k |  v
        ---+-----
         2 | bar
         3 | jar
         1 | tar
        (3 rows)
      )#"
  ));

  // Backup.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Restore should notice that the index it creates from ysql_dump file (1 tablet) differs from
  // the external snapshot (3 tablets), so it should adjust to match the snapshot (3 tablets).
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // Verify data.
  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT * FROM $0 ORDER BY v", table_name),
      R"#(
         k |  v
        ---+-----
         2 | bar
         3 | jar
         1 | tar
        (3 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// The backup script should disable automatic tablet splitting temporarily to avoid race conditions.
TEST_F(YBBackupTest,
       YB_DISABLE_TEST_IN_SANITIZERS(TestBackupDisablesAutomaticTabletSplitting)) {
  const string table_name = "mytbl";

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY)", table_name)));
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (generate_series(1, 1000))", table_name), 1000));

  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_shard_count_per_node", "100"));
  // This threshold is set to a value less than the initial tablet size (~12KB) so they can split
  // but larger than the child tablet size (~6KB) to avoid a situation where we repeatedly try to
  // split tablets that are too small to be split.
  ASSERT_OK(cluster_->SetFlagOnMasters("tablet_split_low_phase_size_threshold_bytes", "10000"));
  ASSERT_OK(cluster_->SetFlagOnMasters("process_split_tablet_candidates_interval_msec", "60000"));
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_automatic_tablet_splitting", "true"));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte",
       "--TEST_sleep_after_find_snapshot_dirs", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
       YB_DISABLE_TEST_IN_SANITIZERS(BackupRaceWithDropTable)) {
  // disabling test since ybc doesn't support --TEST_drop_table_before_upload
  if (UseYbController()) {
    return;
  }
  const string table_name = "mytbl";

  // Create table.
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY)", table_name)));
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (generate_series(1, 1000))", table_name), 1000));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte",
       "--TEST_drop_table_before_upload", "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));

  // Check that the restored database has the new table with data.
  SetDbName("yugabyte_new");
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * FROM mytbl WHERE k <= 5 ORDER BY k ASC",
      R"#(
         k
        ---
         1
         2
         3
         4
         5
        (5 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
       YB_DISABLE_TEST_IN_SANITIZERS(BackupRaceWithDropColocatedTable)) {
  const string table_name = "mytbl";
  // Create colocated database.
  ASSERT_RESULT(RunPsqlCommand("CREATE DATABASE demo WITH colocation=true"));

  // Create table.
  SetDbName("demo");
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY)", table_name)));
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 VALUES (generate_series(1, 1000))", table_name), 1000));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.demo",
       "--TEST_drop_table_before_upload", "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.demo_new", "restore"}));

  // Check that the restored database has the new table with data.
  SetDbName("demo_new");
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT * FROM mytbl WHERE k <= 5 ORDER BY k ASC",
      R"#(
         k
        ---
         1
         2
         3
         4
         5
        (5 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// When trying to run yb_admin with a command that is not supported, we should get a
// YbAdminOpNotSupportedException.
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYBAdminUnsupportedCommands)) {
  // need to disable yb_backup.py specific test for yb controller
  if (UseYbController()) {
    return;
  }
  // Dummy command for yb_backup.py, no restore actually runs.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--TEST_yb_admin_unsupported_commands", "restore"}));
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBFailSnapshotTest: public YBBackupTest {
  void SetUp() override {
    YBBackupTest::SetUp();
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    pgwrapper::PgCommandTestBase::UpdateMiniClusterOptions(options);
  }
};

TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestFailBackupRestore),
          YBFailSnapshotTest) {
  // temp disabling this test
  // todo(asharma) debug why this works locally but not on jenkins
  if (UseYbController()) {
    return;
  }
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(3), client_.get(), &table_);
  const string& keyspace = table_.name().namespace_name();
  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", keyspace, "create"}));

  // Set the flag to mark snapshots as failed after creating the backup
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_mark_snapshot_as_failed", "true"));

  Status s = RunBackupCommand(
    {"--backup_location", backup_dir, "--keyspace", "new_" + keyspace, "restore"});
  ASSERT_NOK(s);

  if (UseYbController()) {
    ASSERT_STR_CONTAINS(s.message().ToBuffer(), "YB Controller restore command failed");
  } else {
    ASSERT_STR_CONTAINS(s.message().ToBuffer(), ", restoring failed!");
  }

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYCQLKeyspaceBackupWithLB)) {
  // Create table with a lot of tablets.
  client::kv_table_test::CreateTable(
      client::Transactional::kFalse, CalcNumTablets(20), client_.get(), &table_);
  const string& keyspace = table_.name().namespace_name();

  const string backup_dir = GetTempDir("backup");

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", keyspace, "create"}));

  // Add in a new tserver to trigger the cluster balancer.
  ASSERT_OK(cluster_->AddTabletServer());

  // Start running the restore while the cluster balancer is balancing the load.
  // Use the --TEST_sleep_during_download_dir param to inject a sleep before the rsync calls.
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "new_" + keyspace,
       "--TEST_sleep_during_download_dir", "restore"}));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

// This test is disabled because its implementation relies on restoring over an existing YSQL
// database, which is no longer allowed.  #23302 is the GitHub issue to fix this then undisable it
// for non-sanitizer builds.
TEST_F(YBBackupTest, DISABLED_TestYSQLBackupWithLearnerTS) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v INT)"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (100, 200)"));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (999, 999)"));

  // Create the new DB and the table. Calling 'ysqlsh YSQL_Dump' below (from 'yb_backup restore')
  // will not create the table as the table has been already created here. The manual table
  // creation allows to change the number of peers to get the LEARNER peer.
  ASSERT_NO_FATALS(RunPsqlCommand("CREATE DATABASE yugabyte_new WITH TEMPLATE = template0 "
      "ENCODING = 'UTF8' LC_COLLATE = 'C' LC_CTYPE = 'en_US.UTF-8'", "CREATE DATABASE"));
  SetDbName("yugabyte_new"); // Connecting to the second DB from the moment.

  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v INT)"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl",
      R"#(
        k | v
        ---+---
        (0 rows)
      )#"
  ));

  // Wait for a LEARNER peer.
  bool learner_found = false;
  int num_new_ts = 0;
  for (int round = 0; round < 300; ++round) {
    // Add a new TS every 60 seconds to trigger the cluster balancer and
    // so to trigger creation of new peers for existing tables.
    if (round % 60 == 0 && num_new_ts < 3) {
      ++num_new_ts;
      LOG(INFO) << "Add new TS " << num_new_ts;
      ASSERT_OK(cluster_->AddTabletServer());

      // Delay a new peer commiting from LEARNER to FOLLOWER.
      vector<ExternalTabletServer*> tservers = cluster_->tserver_daemons();
      for (ExternalTabletServer* ts : tservers) {
        ASSERT_OK(cluster_->SetFlag(ts, "inject_delay_commit_pre_voter_to_voter_secs", "20"));
      }
    }

    auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations("yugabyte_new", "mytbl"));
    for (const master::TabletLocationsPB& loc : tablets) {
      for (const auto& replica : loc.replicas()) {
        if (replica.role() != PeerRole::LEADER && replica.role() != PeerRole::FOLLOWER) {
          learner_found = true;
          break;
        }
      }
      if (learner_found) {
        break;
      }
    }

    LOG(INFO) << "Learner found = " << learner_found << " round = " << round;
    if (learner_found) {
      break;
    }
    std::this_thread::sleep_for(1s);
  }

  // LEARNER is found in ~90% of runs.
  if (!learner_found) {
    LOG(WARNING) << "Could not catch the LEARNER TS";
  }

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl ORDER BY k",
      R"#(
          k  |  v
        -----+-----
         100 | 200
        (1 row)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}


TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLBackupWithPartialDeletedTables)) {
  // Test backups on tables that are deleted in the YSQL layer but not in docdb, see gh #13361.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_keep_docdb_table_on_ysql_drop_table", "true"));

  // Create two tables with data.
  const string good_table = "mytbl";
  const string dropped_table = "droppedtbl";
  for (const auto& tbl : {good_table, dropped_table}) {
    ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", tbl)));
    ASSERT_NO_FATALS(InsertOneRow(Format("INSERT INTO $0 (k, v) VALUES (100, 200)", tbl)));
  }
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d",
      R"#(
                   List of relations
         Schema |    Name    | Type  |  Owner
        --------+------------+-------+----------
         public | droppedtbl | table | yugabyte
         public | mytbl      | table | yugabyte
        (2 rows)
      )#"));  // Sorted by table name.

  // Drop one table.
  ASSERT_NO_FATALS(RunPsqlCommand(Format("DROP TABLE $0", dropped_table), "DROP TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d",
      R"#(
                 List of relations
         Schema | Name  | Type  |  Owner
        --------+-------+-------+----------
         public | mytbl | table | yugabyte
        (1 row)
      )#"));
  // Verify that dropped table is still present in docdb layer.
  vector<client::YBTableName> listed_tables = ASSERT_RESULT(client_->ListTables(dropped_table));
  ASSERT_EQ(listed_tables.size(), 1);

  // Take a backup, ensure that this passes despite the state of dropped_table.
  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));

  // Now try to restore the backup and ensure that only the first table was restored.
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte_new", "restore"}));
  SetDbName("yugabyte_new"); // Connecting to the second DB.

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT k, v FROM $0 ORDER BY k", good_table),
      R"#(
          k  |  v
        -----+-----
         100 | 200
        (1 row)
      )#"
  ));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "\\d",
      R"#(
                 List of relations
         Schema | Name  | Type  |  Owner
        --------+-------+-------+----------
         public | mytbl | table | yugabyte
        (1 row)
      )#"));
}

// Test restore_snapshot operation, where one of the tablets involved in the restore snapshot
// operation is already deleted (For example: due to drop table command).
// 1. Create 2 tables (t1,t2) each with 3 pre-split tablets.
// 2. Insert 100 rows in each table.
// 3. Create a database snapshot.
// 4- DROP TABLE t1 (which deletes its tablets).
// 5- Restore the database to 3.
// 6- Assert that the restoration failes.
TEST_F(YBBackupTest, YB_DISABLE_TEST_IN_SANITIZERS(TestRestoreSnapshotWithDeletedTablets)) {
  const string default_db = "yugabyte";
  const string table_name = "mytbl1";
  const string table_name2 = "mytbl2";
  // Step 1
  LOG(INFO) << Format("Create table '$0'", table_name);
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v INT)", table_name)));
  LOG(INFO) << Format("Create table '$0'", table_name2);
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v INT)", table_name2)));
  LOG(INFO) << "Insert values";
  // Step 2
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 (k,v) SELECT i,i FROM generate_series(1,100) AS i", table_name), 100));
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 (k,v) SELECT i,i FROM generate_series(1,100) AS i", table_name2),
      100));
  // Step 3
  auto table1_id = ASSERT_RESULT(client_->ListTables(table_name))[0].table_id();
  auto table2_id = ASSERT_RESULT(client_->ListTables(table_name2))[0].table_id();
  std::vector<TableId> table_ids = {table1_id, table2_id};
  LOG(INFO) << "Create snapshot";
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_ids));
  // Step 4
  LOG(INFO) << Format("Drop Table: $0", table_name);
  ASSERT_NO_FATALS(RunPsqlCommand(Format("DROP TABLE $0", table_name), "DROP TABLE"));
  // Restore the snapshot after mytbl1 has been deleted
  LOG(INFO) << "Start Restore snapshot";
  auto restoration_id = ASSERT_RESULT(snapshot_util_->StartRestoration(snapshot_id));
  // Make sure the restoration process fails
  LOG(INFO) << "Wait restoration to fail";
  ASSERT_OK(
      snapshot_util_->WaitRestorationInState(restoration_id, master::SysSnapshotEntryPB::RESTORED));
}

TEST_F(YBBackupTest,
    YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRestoreSimpleKeyspaceToKeyspaceWithHyphen)) {
  DoTestYSQLKeyspaceWithHyphenBackupRestore("yugabyte", "yugabyte-restored");
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
    YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRestoreKeyspaceWithHyphenToKeyspaceWithHyphen)) {
  DoTestYSQLKeyspaceWithHyphenBackupRestore("yugabyte-hyphen", "yugabyte-restored");
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
    YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLRestoreKeyspaceWithHyphenToSimpleKeyspace)) {
  DoTestYSQLKeyspaceWithHyphenBackupRestore("yugabyte-hyphen", "yugabyte_restored");
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
       YB_DISABLE_TEST_IN_SANITIZERS(TestColocatedTableUniqueConstraint)) {
  const string table_name = "mytbl";
  // Create colocated database.
  ASSERT_RESULT(RunPsqlCommand("CREATE DATABASE demo WITH colocation=true"));

  // Create table.
  SetDbName("demo");
  ASSERT_NO_FATALS(CreateTable(Format("CREATE TABLE $0 (k INT, v INT UNIQUE)", table_name)));
  ASSERT_NO_FATALS(InsertRows(
      Format("INSERT INTO $0 SELECT i, i FROM generate_series(1, 1000) i", table_name), 1000));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.demo", "create"}));

  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.demo_new", "restore"}));

  SetDbName("demo_new");
  ASSERT_NO_FATALS(RunPsqlCommand(Format(
      "/*+IndexOnlyScan($0)*/ SELECT v FROM $1 WHERE v <= 5 ORDER BY v", table_name, table_name),
      R"#(
         v
        ---
         1
         2
         3
         4
         5
        (5 rows)
      )#"
  ));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

TEST_F(YBBackupTest,
       YB_DISABLE_TEST_IN_SANITIZERS(YBFailColocationTest)) {
  ASSERT_RESULT(RunPsqlCommand("CREATE DATABASE db WITH colocation=true"));

  const std::string main_script = R"(
CREATE TABLE employees_hash(id text, name text, age int) PARTITION BY RANGE (age);
CREATE TABLE employees_hash_age_changes_25 PARTITION OF employees_hash FOR VALUES FROM (0) TO (25);
INSERT INTO employees_hash(id, name, age) VALUES (1, 'Hermione', 15);
ALTER TABLE employees_hash ADD CONSTRAINT employees_hash_unique_id UNIQUE (id, age);
  )";

  SetDbName("db");

  ASSERT_RESULT(RunPsqlCommand(main_script));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.db", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.db2", "restore"}));

  SetDbName("db");
  auto query = R"(
SELECT /*+ IndexOnlyScan(employees_hash_age_changes_25 employees_hash_age_changes_25_id_age_key) */
COUNT(*) FROM employees_hash_age_changes_25;
  )";
  Result<std::string> result{""};
  ASSERT_NO_FATALS(result = RunPsqlCommand(query));
  ASSERT_OK(result);
  LOG(INFO) << "result: " << *result;

  SetDbName("db2");
  ASSERT_NO_FATALS(RunPsqlCommand(query, *result));
  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBBackupTestCboEnabled : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_yb_enable_cbo=on");
  }
};

TEST_F_EX(YBBackupTest,
          YB_DISABLE_TEST_IN_SANITIZERS(TestYSQLBackupRestoreStats),
          YBBackupTestCboEnabled) {
  const string kTableName = "stats_tbl";
  const string restore_db = "backup_stats_restored_db";

  auto cbo_value = ASSERT_RESULT(RunPsqlCommand("SHOW yb_enable_cbo"));
  ASSERT_STR_CONTAINS(cbo_value, "on");

  ASSERT_NO_FATALS(
      CreateTable(Format("CREATE TABLE $0 (id INT PRIMARY KEY, value TEXT)",
                         kTableName)));
  ASSERT_NO_FATALS(CreateIndex(Format("CREATE INDEX ON $0 (value)", kTableName)));
  ASSERT_NO_FATALS(InsertRows(
      Format(
          "INSERT INTO $0 (id, value) "
          "SELECT i, md5(i::TEXT) FROM generate_series(1, 1000) AS i",
          kTableName),
      1000));
  ASSERT_NO_FATALS(RunPsqlCommand(Format("ANALYZE $0", kTableName), "ANALYZE"));

  ASSERT_NO_FATALS(RunPsqlCommand(
      Format("SELECT relpages, reltuples, relallvisible "
             "FROM pg_class WHERE oid = '$0'::regclass",
             kTableName),
      R"#(
         relpages | reltuples | relallvisible
        ----------+-----------+---------------
                0 |      1000 |             0
        (1 row)
      )#"));

  auto get_relation_stats = [this, kTableName]() {
    return RunPsqlCommand(Format(
        "SELECT relpages, reltuples, relallvisible FROM pg_class "
        "WHERE oid = '$0'::regclass",
        kTableName));
  };

  const auto initial_relation_stats = ASSERT_RESULT(get_relation_stats());
  LOG(INFO) << "Relation stats before backup: " << initial_relation_stats;

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", Format("ysql.$0", restore_db), "restore"}));

  SetDbName(restore_db);
  cbo_value = ASSERT_RESULT(RunPsqlCommand("SHOW yb_enable_cbo"));
  ASSERT_STR_CONTAINS(cbo_value, "on");
  ASSERT_EQ(initial_relation_stats, ASSERT_RESULT(get_relation_stats()));

  LOG(INFO) << "Test finished: " << CURRENT_TEST_CASE_AND_TEST_NAME_STR();
}

class YBBackupTestShortHistoryRetention : public YBBackupTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    // Make the restore's dropped-column deletion eligible for GC on the very next compaction.
    options->extra_tserver_flags.push_back("--timestamp_history_retention_interval_sec=0");
    options->extra_tserver_flags.push_back("--history_cutoff_propagation_interval_ms=1");
  }
};

TEST_F(YBBackupTestShortHistoryRetention, TestDroppedMiddleColumnSurvivesCompaction) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE repro_tbl (a INT PRIMARY KEY, b INT, c INT)"));
  ASSERT_NO_FATALS(RunPsqlCommand("ALTER TABLE repro_tbl DROP COLUMN b", "ALTER TABLE"));
  ASSERT_NO_FATALS(RunPsqlCommand("TRUNCATE TABLE repro_tbl", "TRUNCATE TABLE"));

  ASSERT_NO_FATALS(InsertRows(
      "INSERT INTO repro_tbl (a, c) SELECT i, i * 1000 FROM generate_series(1, 100) i", 100));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(
      RunBackupCommand({"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  DropPsqlDatabase("yugabyte");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "restore"}));

  // The restored data is correct immediately after restore.
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT COUNT(*) FROM repro_tbl WHERE c = a * 1000", "100", /* tuples_only */ true));

  // Flush + compact the restored table. Compaction drops every value under column c's DocDB id
  // because that id is still in the tablet's del_columns.
  const auto table_id = ASSERT_RESULT(GetTableId("repro_tbl", "post-restore", "yugabyte"));
  ASSERT_OK(client_->FlushTables(
      {table_id}, /* timeout */ MonoDelta::FromSeconds(60), /* add_indexes */ false));
  ASSERT_OK(client_->CompactTables({table_id}));

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT COUNT(*) FROM repro_tbl WHERE c = a * 1000", "100", /* tuples_only */ true));
}

class YBBackupBloomFilterPrefixTest : public YBBackupTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    YBBackupTest::UpdateMiniClusterOptions(options);
    constexpr auto kFlag = "ysql_yb_enable_prefix_columns_bloom_filter";
    options->extra_tserver_flags.push_back(Format("--allowed_preview_flags_csv=$0", kFlag));
    options->extra_tserver_flags.push_back(Format("--$0=true", kFlag));
  }
};

// The restored table can have another yb_bloom_filter_prefix_columns value than the one in the
// snapshot. The restore should succeed and keep all rows.
TEST_F(YBBackupBloomFilterPrefixTest,
       YB_DISABLE_TEST_IN_SANITIZERS(RestoreWithDifferentPrefixColumns)) {
  ASSERT_NO_FATALS(CreateTable(
      "CREATE TABLE prefix_t (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) "
      "WITH (yb_bloom_filter_prefix_columns = 2))"));
  ASSERT_NO_FATALS(InsertRows(
      "INSERT INTO prefix_t SELECT i % 10, i, i FROM generate_series(1, 100) i", 100));

  const string backup_dir = GetTempDir("backup");
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.yugabyte", "create"}));
  ASSERT_OK(RunBackupCommand(
      {"--backup_location", backup_dir, "--keyspace", "ysql.restored", "restore"}));

  const auto prefix_columns = [this](const string& db) -> Result<std::optional<uint32_t>> {
    const auto table_id = VERIFY_RESULT(GetTableId("prefix_t", db, db));
    const auto info = VERIFY_RESULT(
        client_->GetYBTableInfoById(table_id, /* include_hidden= */ false));
    return info.schema.table_properties().bloom_filter_prefix_columns();
  };
  ASSERT_EQ(ASSERT_RESULT(prefix_columns("yugabyte")), 2);
  // TODO(bloom_filter): expect 2 when ysql_dump prints the parameter for primary keys.
  ASSERT_EQ(ASSERT_RESULT(prefix_columns("restored")), std::nullopt);

  SetDbName("restored");
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT COUNT(*) FROM prefix_t WHERE k1 = k2 % 10 AND v = k2", "100",
      /* tuples_only */ true));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT v FROM prefix_t WHERE k1 = 3 AND k2 = 13", "13", /* tuples_only */ true));
}

}  // namespace tools
}  // namespace yb
