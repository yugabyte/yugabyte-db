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

#include <algorithm>

#include "yb/cdc/cdc_service.pb.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/integration-tests/cdcsdk_ysql_test_base.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/common/transaction.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_cache.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/tablet/operations/update_txn_operation.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"

DECLARE_bool(change_metadata_use_mvcc);

namespace yb {
namespace cdc {

YB_DEFINE_ENUM(SchemaChangeBelowSafeTime, (kRenameColumn)(kRolledBackAddColumn));

class CDCSDKConsistentStreamTest : public CDCSDKYsqlTest {
 public:
  void TestCDCSDKConsistentStreamWithTabletSplit(CDCCheckpointType checkpoint_type);

  void TestCDCSDKMultipleAlter(CDCCheckpointType checkpoint_type);

  void TestSchemaChangeBelowRequestSafeTime(
      SchemaChangeBelowSafeTime change, TransactionalDdl transactional_ddl);
};

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithManyTransactions)) {

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 40;
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 75;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      1,
      2 * num_batches * inserts_per_batch,
      0,
      0,
      0,
      0,
      2 * num_batches + num_batches * inserts_per_batch,
      2 * num_batches + num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  for (auto record : get_changes_resp.records) {
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);
  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(30301, get_changes_resp.records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithForeignKeys)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 30;
  ASSERT_OK(SetUpWithParams(3, 1, false));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(
      conn.Execute("CREATE TABLE test1(id int primary key, value_1 int) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(
      conn.Execute("CREATE TABLE test2(id int primary key, value_2 int, test1_id int, CONSTRAINT "
                   "fkey FOREIGN KEY(test1_id) REFERENCES test1(id)) SPLIT INTO 1 TABLETS"));

  auto table1 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test2"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table2, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  ASSERT_OK(conn.Execute("INSERT INTO test1 VALUES (1, 1)"));
  ASSERT_OK(conn.Execute("INSERT INTO test1 VALUES (2, 2)"));

  int queries_per_batch = 30;
  int num_batches = 25;
  std::thread t1([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, queries_per_batch, "INSERT INTO test2 VALUES ($0, 1, 1)", 20);
  });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, queries_per_batch, "INSERT INTO test2 VALUES ($0, 1, 1)", 50,
        num_batches * queries_per_batch);
  });

  t1.join();
  t2.join();

  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, queries_per_batch, "UPDATE test2 SET test1_id=2 WHERE id = $0", 30);
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, queries_per_batch, "UPDATE test2 SET test1_id=2 WHERE id = $0", 50,
        num_batches * queries_per_batch);
  });

  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table1.table_id()}, false, 1000, false));
  ASSERT_OK(WaitForFlushTables({table2.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      1, queries_per_batch * num_batches * 2,       queries_per_batch * num_batches * 2,       0, 0,
      0, num_batches * (4 + 2 * queries_per_batch), num_batches * (4 + 2 * queries_per_batch),
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  for (auto record : get_changes_resp.records) {
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);

  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  int total_records = 0;
  for (int i = 0; i < 8; ++i) {
    total_records += expected_count[i];
  }
  ASSERT_EQ(total_records, get_changes_resp.records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithAbortedTransactions)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 30;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_enable_consistent_records) = false;
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  // COMMIT
  ASSERT_OK(WriteRowsHelper(1, 10, &test_cluster_, true));

  // ABORT
  ASSERT_OK(WriteRowsHelper(10, 20, &test_cluster_, false));

  // ABORT
  ASSERT_OK(WriteRowsHelper(20, 30, &test_cluster_, false));

  // COMMIT
  ASSERT_OK(WriteRowsHelper(30, 40, &test_cluster_, true));

  // ROLLBACK
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i < 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 1)", i + 40));
  }
  ASSERT_OK(conn.Execute("ROLLBACK"));

  // END
  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i < 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 1)", i + 50));
  }
  ASSERT_OK(conn.Execute("END"));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      1, 29, 0, 0, 0, 0, 3, 3,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  for (auto record : get_changes_resp.records) {
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);

  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(36, get_changes_resp.records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithTserverRestart)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 75;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i < 150; i++) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO test_table VALUES ($0, 1)", (2 * num_batches * inserts_per_batch) + i));
  }
  ASSERT_OK(conn.Execute("COMMIT"));

  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 20, (2 * num_batches * inserts_per_batch) + 150);
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, (3 * num_batches * inserts_per_batch) + 150);
  });

  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      2,
      4 * num_batches * inserts_per_batch + 150,
      0,
      0,
      0,
      0,
      4 * num_batches + 1 + 2 * num_batches * inserts_per_batch,
      4 * num_batches + 1 + 2 * num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  vector<CDCSDKProtoRecordPB> all_records;
  for (int32_t i = 0; i < get_changes_resp.cdc_sdk_proto_records_size(); i++) {
    auto record = get_changes_resp.cdc_sdk_proto_records(i);
    all_records.push_back(record);
    UpdateRecordCount(record, count);
  }

  // Restart all tservers.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    test_cluster()->mini_tablet_server(i)->Shutdown();
    ASSERT_OK(test_cluster()->mini_tablet_server(i)->Start());
  }
  SleepFor(MonoDelta::FromSeconds(60));

  auto all_pending_changes = GetAllPendingChangesFromCdc(
      stream_id,
      tablets,
      &get_changes_resp.cdc_sdk_checkpoint(),
      0,
      get_changes_resp.safe_hybrid_time());
  for (size_t i = 0; i < all_pending_changes.records.size(); i++) {
    auto record = all_pending_changes.records[i];
    all_records.push_back(record);
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(all_records);
  LOG(INFO) << "Got " << all_records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(60754, all_records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithDDLStatements)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 75;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(AddColumn(&test_cluster_, test_namespace_name, kTableName, kValue2ColumnName, &conn));
  ASSERT_OK(DropColumn(&test_cluster_, test_namespace_name, kTableName, kValueColumnName, &conn));

  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test_table VALUES ($0, 1)",
        20,
        (2 * num_batches * inserts_per_batch));
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test_table VALUES ($0, 1)",
        50,
        (3 * num_batches * inserts_per_batch));
  });

  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      3,
      4 * num_batches * inserts_per_batch,
      0,
      0,
      0,
      0,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  for (size_t i = 0; i < get_changes_resp.records.size(); i++) {
    auto record = get_changes_resp.records[i];
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);
  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(60603, get_changes_resp.records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithLeadershipChange)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 75;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(AddColumn(&test_cluster_, test_namespace_name, kTableName, kValue2ColumnName, &conn));
  ASSERT_OK(DropColumn(&test_cluster_, test_namespace_name, kTableName, kValueColumnName, &conn));

  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test_table VALUES ($0, 1)",
        20,
        (2 * num_batches * inserts_per_batch));
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test_table VALUES ($0, 1)",
        50,
        (3 * num_batches * inserts_per_batch));
  });

  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      4,
      4 * num_batches * inserts_per_batch,
      0,
      0,
      0,
      0,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  size_t first_leader_index = 0;
  size_t first_follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &first_leader_index, &first_follower_index);

  auto get_changes_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  vector<CDCSDKProtoRecordPB> all_records;
  for (int32_t i = 0; i < get_changes_resp.cdc_sdk_proto_records_size(); i++) {
    auto record = get_changes_resp.cdc_sdk_proto_records(i);
    all_records.push_back(record);
    UpdateRecordCount(record, count);
  }

  // Leadership Change.
  StartYbAdminClient();
  ASSERT_OK(StepDownLeader(first_follower_index, tablets[0].tablet_id()));

  auto all_pending_changes = GetAllPendingChangesFromCdc(
      stream_id,
      tablets,
      &get_changes_resp.cdc_sdk_checkpoint(),
      0,
      get_changes_resp.safe_hybrid_time());
  for (size_t i = 0; i < all_pending_changes.records.size(); i++) {
    auto record = all_pending_changes.records[i];
    all_records.push_back(record);
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(all_records);
  LOG(INFO) << "Got " << all_records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(60604, all_records.size());
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithColocation)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLEGROUP tg1"));
  ASSERT_OK(
      conn.ExecuteFormat("CREATE TABLE test1(id int primary key, value_1 int) TABLEGROUP tg1;"));
  ASSERT_OK(
      conn.ExecuteFormat("CREATE TABLE test2(id int primary key, value_1 int) TABLEGROUP tg1;"));

  auto table1 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test2"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table1, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 50;
  int inserts_per_batch = 50;

  std::thread t1([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, inserts_per_batch, "INSERT INTO test1 VALUES ($0, 1)", 20);
  });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test1 VALUES ($0, 1)",
        50,
        num_batches * inserts_per_batch);
  });
  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches, inserts_per_batch, "INSERT INTO test2 VALUES ($0, 1)", 20);
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardQueries(
        num_batches,
        inserts_per_batch,
        "INSERT INTO test2 VALUES ($0, 1)",
        50,
        num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();
  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table1.table_id()}, false, 1000, false));
  ASSERT_OK(WaitForFlushTables({table2.table_id()}, false, 1000, false));

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      2,
      4 * num_batches * inserts_per_batch,
      0,
      0,
      0,
      0,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
      4 * num_batches + 2 * num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  for (size_t i = 0; i < get_changes_resp.records.size(); i++) {
    auto record = get_changes_resp.records[i];
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);
  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(20402, get_changes_resp.records.size());
}

void CDCSDKConsistentStreamTest::TestCDCSDKConsistentStreamWithTabletSplit(
    CDCCheckpointType checkpoint_type) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_aborted_intent_cleanup_ms) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_parent_tablet_deletion_task_retry_secs) = 1;

  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamBasedOnCheckpointType(checkpoint_type));
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 75;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, true));
  ASSERT_OK(test_cluster_.mini_cluster_->CompactTablets());
  WaitUntilSplitIsSuccesful(tablets.Get(0).tablet_id(), table);

  std::thread t3([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 20, (2 * num_batches * inserts_per_batch));
  });
  std::thread t4([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, (3 * num_batches * inserts_per_batch));
  });

  t3.join();
  t4.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, true));
  ASSERT_OK(test_cluster_.mini_cluster_->CompactTablets());

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_after_first_split;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets_after_first_split, nullptr));
  ASSERT_EQ(tablets_after_first_split.size(), 2);

  const int64 expected_total_records = 4 * num_batches * inserts_per_batch;

  std::map<TabletId, CDCSDKCheckpointPB> tablet_to_checkpoint;
  std::map<TabletId, std::vector<CDCSDKProtoRecordPB>> records_by_tablet;
  int64 total_received_records = ASSERT_RESULT(GetChangeRecordCount(
      stream_id, table, tablets, tablet_to_checkpoint, expected_total_records,
      checkpoint_type == CDCCheckpointType::EXPLICIT, records_by_tablet));

  ASSERT_EQ(expected_total_records, total_received_records);

  for (auto iter = records_by_tablet.begin(); iter != records_by_tablet.end(); ++iter) {
    LOG(INFO) << "Checking records consistency for tablet " << iter->first;
    CheckRecordsConsistency(iter->second);
  }
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithTabletSplitExplicit)) {
  TestCDCSDKConsistentStreamWithTabletSplit(CDCCheckpointType::EXPLICIT);
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithTabletSplitImplicit)) {
  TestCDCSDKConsistentStreamWithTabletSplit(CDCCheckpointType::IMPLICIT);
}

TEST_F(CDCSDKConsistentStreamTest, YB_DISABLE_TEST_IN_TSAN(TestCDCSDKHistoricalMaxOpId)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  // Should be -1.-1 in the beginning.
  ASSERT_EQ(GetHistoricalMaxOpId(tablets), OpId::Invalid());

  // Aborted transactions shouldn't change max_op_id.
  ASSERT_OK(WriteRowsHelper(0, 100, &test_cluster_, false));
  SleepFor(MonoDelta::FromSeconds(5));
  ASSERT_EQ(GetHistoricalMaxOpId(tablets), OpId::Invalid());

  // Committed transactions should change max_op_id.
  ASSERT_OK(WriteRowsHelper(100, 200, &test_cluster_, true));
  OpId historical_max_op_id;
  ASSERT_OK(WaitFor(
      [&]() {
        historical_max_op_id = GetHistoricalMaxOpId(tablets);
        return historical_max_op_id > OpId::Invalid();
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));

  // Aborted transactions shouldn't change max_op_id.
  ASSERT_OK(WriteRowsHelper(200, 300, &test_cluster_, false));
  SleepFor(MonoDelta::FromSeconds(5));
  OpId new_historical_max_op_id = GetHistoricalMaxOpId(tablets);
  ASSERT_EQ(new_historical_max_op_id, historical_max_op_id);

  // Committed transactions should change max_op_id.
  ASSERT_OK(WriteRowsHelper(300, 400, &test_cluster_, true));
  ASSERT_OK(WaitFor(
      [&]() {
        new_historical_max_op_id = GetHistoricalMaxOpId(tablets);
        return new_historical_max_op_id > historical_max_op_id;
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKHistoricalMaxOpIdWithTserverRestart)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  // Should be -1.-1 in the beginning.
  ASSERT_EQ(GetHistoricalMaxOpId(tablets), OpId::Invalid());

  // Committed transactions should change max_op_id.
  ASSERT_OK(WriteRowsHelper(0, 100, &test_cluster_, true));
  OpId historical_max_op_id;
  ASSERT_OK(WaitFor(
      [&]() {
        historical_max_op_id = GetHistoricalMaxOpId(tablets);
        return historical_max_op_id > OpId::Invalid();
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));

  // Restart all tservers.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    test_cluster()->mini_tablet_server(i)->Shutdown();
    ASSERT_OK(test_cluster()->mini_tablet_server(i)->Start());
  }

  // Should be same as before restart.
  ASSERT_OK(WaitFor(
      [&]() { return GetHistoricalMaxOpId(tablets) == historical_max_op_id; },
      MonoDelta::FromSeconds(30),
      "historical_max_op_id should be same as before restart"));
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKHistoricalMaxOpIdTserverRestartWithFlushTables)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  // Flushed transactions are replayed only if there is a cdc stream.
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  // Should be -1.-1 in the beginning.
  ASSERT_EQ(GetHistoricalMaxOpId(tablets), OpId::Invalid());

  // Committed transactions should change max_op_id.
  ASSERT_OK(WriteRowsHelper(0, 100, &test_cluster_, true));
  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, true));

  OpId historical_max_op_id;
  ASSERT_OK(WaitFor(
      [&]() {
        historical_max_op_id = GetHistoricalMaxOpId(tablets);
        return historical_max_op_id > OpId::Invalid();
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));

  // Restart all tservers.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    test_cluster()->mini_tablet_server(i)->Shutdown();
    ASSERT_OK(test_cluster()->mini_tablet_server(i)->Start());
  }

  // Should be same as before restart.
  ASSERT_OK(WaitFor(
      [&]() { return GetHistoricalMaxOpId(tablets) == historical_max_op_id; },
      MonoDelta::FromSeconds(30),
      "historical_max_op_id should be same as before restart"));
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKHistoricalMaxOpIdWithTabletSplit)) {
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  // Should be -1.-1 in the beginning.
  ASSERT_EQ(GetHistoricalMaxOpId(tablets), OpId::Invalid());

  // Committed transactions should change max_op_id.
  ASSERT_OK(WriteRowsHelper(0, 100, &test_cluster_, true));
  OpId historical_max_op_id;
  ASSERT_OK(WaitFor(
      [&]() {
        historical_max_op_id = GetHistoricalMaxOpId(tablets);
        return historical_max_op_id > OpId::Invalid();
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, true));
  ASSERT_OK(test_cluster_.mini_cluster_->CompactTablets());
  WaitUntilSplitIsSuccesful(tablets.Get(0).tablet_id(), table);

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_after_first_split;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets_after_first_split, nullptr));
  ASSERT_EQ(tablets_after_first_split.size(), 2);

  // Should be same as before split.
  OpId new_historical_max_op_id = GetHistoricalMaxOpId(tablets_after_first_split);
  ASSERT_EQ(new_historical_max_op_id, OpId::Invalid());
  new_historical_max_op_id = GetHistoricalMaxOpId(tablets_after_first_split, 1);
  ASSERT_EQ(new_historical_max_op_id, OpId::Invalid());

  ASSERT_OK(WriteRowsHelper(1000, 2000, &test_cluster_, true));
  ASSERT_OK(WaitFor(
      [&]() {
        return (GetHistoricalMaxOpId(tablets_after_first_split) > historical_max_op_id) &&
               (GetHistoricalMaxOpId(tablets_after_first_split, 1) > historical_max_op_id);
      },
      MonoDelta::FromSeconds(5),
      "historical_max_op_id should change"));
}

void CDCSDKConsistentStreamTest::TestCDCSDKMultipleAlter(CDCCheckpointType checkpoint_type) {
  const int num_tservers = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_OK(SetUpWithParams(num_tservers, 1, false));
  const uint32_t num_tablets = 1;
  // Creates a table with a key, and value column.
  auto table = ASSERT_RESULT(CreateTable(
      &test_cluster_, test_namespace_name, kTableName, num_tablets));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, /* partition_list_version =*/nullptr));
  ASSERT_EQ(tablets.size(), num_tablets);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));

  // Create CDC stream.
  auto stream_id = ASSERT_RESULT(CreateDBStreamBasedOnCheckpointType(checkpoint_type));
  auto resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets));
  ASSERT_FALSE(resp.has_error());

  ASSERT_OK(WriteRowsHelper(1 /* start */, 11 /* end */, &test_cluster_, true));
  // Call Getchanges
  GetChangesResponsePB change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  // Validate the columns and insert counts.
  ValidateColumnCounts(change_resp, 2);
  ValidateInsertCounts(change_resp, 10);

  for (int nonkey_column_count = 2; nonkey_column_count < 15; ++nonkey_column_count) {
    std::string added_column_name = "value_" + std::to_string(nonkey_column_count);
    ASSERT_OK(AddColumn(&test_cluster_, test_namespace_name, kTableName, added_column_name, &conn));
    ASSERT_OK(WriteRowsHelper(
        nonkey_column_count * 10 + 1 /* start */,
        nonkey_column_count * 10 + 11 /* end */,
        &test_cluster_,
        true,
        3,
        kTableName,
        {added_column_name}));
  }
  LOG(INFO) << "Added columns and pushed required records";
  constexpr size_t expected_records =
      13 * 10 + 13; /* number of add columns 'times' insert per batch + expected DDL records */

  std::vector<CDCSDKProtoRecordPB> seen_records;
  ASSERT_OK(WaitFor(
      [&]() -> bool {
        change_resp =
            EXPECT_RESULT(GetChangesFromCDC(stream_id, tablets, &change_resp.cdc_sdk_checkpoint()));

        for (const auto& record : change_resp.cdc_sdk_proto_records()) {
          seen_records.push_back(record);
        }

        if (seen_records.size() >= expected_records) return true;
        return false;
      },
      MonoDelta::FromSeconds(120),
      "Did not get all the expected records"));
  LOG(INFO) << "Got all required records";

  uint seen_ddl_records = 0;
  for (const auto& record : seen_records) {
    if (record.row_message().op() == RowMessage::DDL) {
      seen_ddl_records += 1;
    } else if (record.row_message().op() == RowMessage::INSERT) {
      auto key_value = record.row_message().new_tuple(0).datum_int32();
      auto expected_column_count = std::ceil(key_value / 10.0);
      ASSERT_EQ(record.row_message().new_tuple_size(), expected_column_count);
    }
  }

  ASSERT_GE(seen_ddl_records, 13);
}

TEST_F(CDCSDKConsistentStreamTest, YB_DISABLE_TEST_IN_TSAN(CDCSDKMultipleAlterExplicit)) {
  TestCDCSDKMultipleAlter(CDCCheckpointType::EXPLICIT);
}

TEST_F(CDCSDKConsistentStreamTest, YB_DISABLE_TEST_IN_TSAN(CDCSDKMultipleAlterImplicit)) {
  TestCDCSDKMultipleAlter(CDCCheckpointType::IMPLICIT);
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKConsistentStreamWithRandomReqSafeTimeChanges)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_stream_records_threshold_size_bytes) = 64_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  auto stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  int num_batches = 25;
  int inserts_per_batch = 100;

  std::thread t1(
      [&]() -> void { PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20); });
  std::thread t2([&]() -> void {
    PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  auto get_changes_resp = GetAllPendingChangesWithRandomReqSafeTimeChanges(stream_id, tablets);
  std::unordered_set<int32_t> seen_unique_pk_values;
  for (auto record : get_changes_resp.records) {
    if (record.row_message().op() == RowMessage::INSERT) {
      const int32_t& pk_value = record.row_message().new_tuple(0).datum_int32();
      seen_unique_pk_values.insert(pk_value);
    }
  }

  ASSERT_EQ(seen_unique_pk_values.size(), 5000);
}

TEST_F(CDCSDKConsistentStreamTest,
       YB_DISABLE_TEST_IN_TSAN(TestCDCSDKMakesProgressWithLongRunningTxn)) {
  ASSERT_EQ(FLAGS_cdc_resolve_intent_lag_threshold_ms, 500);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_resolve_intent_lag_threshold_ms) = 10 * 1000;
  ASSERT_OK(SetUpWithParams(3, 1, false));
  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);

  // Flushed transactions are replayed only if there is a cdc stream.
  xrepl::StreamId stream_id = ASSERT_RESULT(CreateDBStreamWithReplicationSlot());
  auto set_resp = ASSERT_RESULT(SetCDCCheckpoint(stream_id, tablets, OpId::Min()));
  ASSERT_FALSE(set_resp.has_error());

  // Initiate a transaction with 'BEGIN' statement. But do not commit it.
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i < 100; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, $1)", i, i + 1));
  }

  // Commit another transaction while we still have the previous one open.
  ASSERT_OK(WriteRowsHelper(100, 200, &test_cluster_, true));
  ASSERT_OK(WaitForFlushTables({table.table_id()}, false, 1000, false));

  uint32 seen_insert_records = 0;
  auto update_insert_count = [&](const GetChangesResponsePB& change_resp) {
    for (const auto& record : change_resp.cdc_sdk_proto_records()) {
      if (record.row_message().op() == RowMessage::INSERT) {
        seen_insert_records += 1;
      }
    }
  };

  // Initially we will not see any records, even though we have a committed transaction, because the
  // running transaction holds back the consistent_safe_time.
  GetChangesResponsePB change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  update_insert_count(change_resp);
  ASSERT_EQ(seen_insert_records, 0);
  change_resp =
      ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets, &change_resp.cdc_sdk_checkpoint()));
  update_insert_count(change_resp);
  ASSERT_EQ(seen_insert_records, 0);

  // Eventually, after FLAGS_cdc_resolve_intent_lag_threshold_ms time we should see the records for
  // the committed transaction.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        change_resp =
            VERIFY_RESULT(GetChangesFromCDC(stream_id, tablets, &change_resp.cdc_sdk_checkpoint()));
        update_insert_count(change_resp);
        if (seen_insert_records == 100) return true;

        return false;
      },
      MonoDelta::FromSeconds(30), "Did not see all expected records"));
}

TEST_F(CDCSDKYsqlTest, TestConsistentSnapshotWithCDCSDKConsistentStream) {
  google::SetVLOGLevel("cdc*", 0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 40;
  auto tablets = ASSERT_RESULT(SetUpCluster());
  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, kTableName));
  ASSERT_OK(WriteRows(1 /* start */, 201 /* end */, &test_cluster_));

  xrepl::StreamId stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());

  // GetCheckpoint after snapshot bootstrap (done as part of stream creation itself).
  auto cp_resp = ASSERT_RESULT(GetCDCSDKSnapshotCheckpoint(stream_id, tablets[0].tablet_id()));

  int num_batches = 5;
  int inserts_per_batch = 100;

  std::thread t1([&]() -> void {
      PerformSingleAndMultiShardInserts(num_batches, inserts_per_batch, 20, 201);
  });
  std::thread t2([&]() -> void {
      PerformSingleAndMultiShardInserts(
        num_batches, inserts_per_batch, 50, 201 + num_batches * inserts_per_batch);
  });

  t1.join();
  t2.join();

  // Count the number of snapshot READs.
  uint32_t reads_snapshot = 0;
  bool first_read = true;
  GetChangesResponsePB change_resp;
  GetChangesResponsePB change_resp_updated;
  while (true) {
    if (first_read) {
      change_resp_updated = ASSERT_RESULT(UpdateCheckpoint(stream_id, tablets, cp_resp));
      first_read = false;
    } else {
      change_resp_updated = ASSERT_RESULT(UpdateCheckpoint(stream_id, tablets, &change_resp));
    }

    uint32_t record_size = change_resp_updated.cdc_sdk_proto_records_size();
    uint32_t read_count = 0;
    for (uint32_t i = 0; i < record_size; ++i) {
      const CDCSDKProtoRecordPB record = change_resp_updated.cdc_sdk_proto_records(i);
      if (record.row_message().op() == RowMessage::READ) {
        read_count++;
      }
    }

    reads_snapshot += read_count;
    change_resp = change_resp_updated;

    // End of the snapshot records.
    if (change_resp_updated.cdc_sdk_checkpoint().write_id() == 0 &&
        change_resp_updated.cdc_sdk_checkpoint().snapshot_time() == 0) {
      change_resp_updated = ASSERT_RESULT(UpdateSnapshotDone(stream_id, tablets));
      break;
    }
  }
  ASSERT_EQ(reads_snapshot, 200);

  // The count array stores counts of DDL, INSERT, UPDATE, DELETE, READ, TRUNCATE, BEGIN, COMMIT in
  // that order.
  const int expected_count[] = {
      0,
      2 * num_batches * inserts_per_batch,
      0,
      0,
      0,
      0,
      2 * num_batches + num_batches * inserts_per_batch,
      2 * num_batches + num_batches * inserts_per_batch,
  };
  int count[] = {0, 0, 0, 0, 0, 0, 0, 0};

  auto get_changes_resp =
      GetAllPendingChangesFromCdc(stream_id, tablets, &change_resp_updated.cdc_sdk_checkpoint());
  for (auto record : get_changes_resp.records) {
    UpdateRecordCount(record, count);
  }

  CheckRecordsConsistency(get_changes_resp.records);
  LOG(INFO) << "Got " << get_changes_resp.records.size() << " records.";
  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], count[i]);
  }
  ASSERT_EQ(2020, get_changes_resp.records.size());
}

TEST_F(CDCSDKConsistentStreamTest, TestReadingOfWALSegmentBySegment) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_segment_size_bytes) = 10_KB;

  auto tablet = ASSERT_RESULT(SetUpWithOneTablet(3, 1, false));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());

  uint32_t batch_size = 100;
  uint32_t total_single_shard_txns = 5000;
  uint32_t total_multi_shard_txns = 50;

  auto expected_count = PerformSingleAndMultiShardInsertsInSeparateThreads(
      total_single_shard_txns, total_multi_shard_txns, batch_size, &test_cluster_);

  GetAllPendingChangesResponse change_resp;

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        change_resp = GetAllPendingChangesFromCdc(stream_id, tablet);
        return change_resp.records.size() ==
               1 + 3 * total_single_shard_txns +
                   2 * (total_multi_shard_txns * batch_size + 2 * total_multi_shard_txns);
      },
      MonoDelta::FromSeconds(15), "Timed out waiting for records"));

  for (int i = 0; i < 8; i++) {
    ASSERT_EQ(expected_count[i], change_resp.record_count[i]);
  }
}

TEST_F(CDCSDKConsistentStreamTest, TestReadingOfWALWithUncommittedTxn) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_resolve_intent_lag_threshold_ms) = 5 * 60 * 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_segment_size_bytes) = 10_KB;

  auto tablet = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());

  // Start a txn and do not commit it.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table values (999999, 999999)"));

  int batch_size = 100;
  int total_single_shard_txns = 5000;
  int total_multi_shard_txns = 50;

  auto expected_count = PerformSingleAndMultiShardInsertsInSeparateThreads(
      total_single_shard_txns, total_multi_shard_txns, batch_size, &test_cluster_, 1);

  // Since there exists a running txn with start time lesser than any other committed txn we will
  // not receive any records in the GetChanges response.
  auto get_change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablet));
  ASSERT_EQ(get_change_resp.cdc_sdk_proto_records_size(), 0);

  ASSERT_OK(conn.Execute("COMMIT"));

  auto change_resp = GetAllPendingChangesFromCdc(stream_id, tablet);

  for (int i = 1; i < 8; i++) {
    ASSERT_EQ(expected_count[i], change_resp.record_count[i]);
  }
}

TEST_F(CDCSDKConsistentStreamTest, TestConsumptionContinuationAfterSegmentGC) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_segment_size_bytes) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 5;

  ASSERT_OK(SetUpWithParams(1, 1, false));

  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  TableId table_id = ASSERT_RESULT(GetTableId(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;

  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, /* partition_list_version=*/nullptr));
  ASSERT_EQ(tablets.size(), 1);
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());

  ASSERT_OK(WriteRows(0, 100, &test_cluster_));

  auto change_resp = GetAllPendingChangesFromCdc(stream_id, tablets);
  ASSERT_EQ(change_resp.records.size(), 301);

  GetChangesRequestPB change_req;
  PrepareChangeRequestWithExplicitCheckpoint(
      &change_req, stream_id, tablets, &change_resp.checkpoint, &change_resp.checkpoint);
  auto empty_resp = ASSERT_RESULT(GetChangesFromCDC(change_req));
  ASSERT_EQ(empty_resp.cdc_sdk_proto_records_size(), 0);

  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    for (const auto& tablet_peer : test_cluster()->GetTabletPeers(i)) {
      if (tablet_peer->tablet_id() == tablets[0].tablet_id()) {
        auto log = tablet_peer->log();
        ASSERT_OK(log->AllocateSegmentAndRollOver());
      }
    }
  }

  ASSERT_OK(WriteRows(100, 200, &test_cluster_));

  ASSERT_OK(WaitForFlushTables(
      {table.table_id()}, /* add_indexes = */ false, /* timeout_secs = */ 100,
      /* is_compaction = */ false));

  SleepFor(MonoDelta::FromSeconds(FLAGS_log_min_seconds_to_retain * kTimeMultiplier));
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    for (const auto& tablet_peer : test_cluster()->GetTabletPeers(i)) {
      if (tablet_peer->tablet_id() == tablets[0].tablet_id()) {
        ASSERT_OK(tablet_peer->RunLogGC());
      }
    }
  }

  change_resp = GetAllPendingChangesFromCdc(stream_id, tablets, &empty_resp.cdc_sdk_checkpoint());
  ASSERT_EQ(change_resp.records.size(), 300);
}

TEST_F(CDCSDKConsistentStreamTest, TestGetChangesDuringLoadTxn) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_resolve_intent_lag_threshold_ms) = 5 * 60 * 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_load_txn_for_cdc) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;

  auto tablet = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  auto tablet_peer =
      ASSERT_RESULT(GetLeaderPeerForTablet(test_cluster(), tablet.begin()->tablet_id()));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());

  // Perform txn 1 and commit it.
  ASSERT_OK(WriteRowsHelper(0, 2, &test_cluster_, true /* commit */));

  // Start txn 2 but do not commit it.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table values (999999, 999999)"));

  // Perform txn 3 and commit it.
  ASSERT_OK(WriteRowsHelper(2, 4, &test_cluster_, true /* commit */));

  // Since load transactions is in progress we should not ship any records.
  auto get_change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablet));
  ASSERT_EQ(get_change_resp.cdc_sdk_proto_records_size(), 0);

  // Simulate load txn complete by switching off the flag.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_load_txn_for_cdc) = false;

  // Now that load transactions is complete, we can ship txn 1 (BEGIN, DDL, 2 INSERTS, COMMIT).
  // However, since txn 2 is running, we will not ship txn 2 and 3.
  get_change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablet));
  ASSERT_EQ(get_change_resp.cdc_sdk_proto_records_size(), 5);

  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto tablet_safe = VERIFY_RESULT(tablet_peer->shared_tablet());
        return tablet_safe->GetMinStartHTRunningTxnsForCDCProducer() == HybridTime::kMax;
      },
      MonoDelta::FromSeconds(60), "Timed out waiting for the commit of running txn."));

  // Now that there are no running transactions we can ship all the records from all the
  // transactions.
  get_change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablet));
  ASSERT_EQ(get_change_resp.cdc_sdk_proto_records_size(), 12);
}

namespace {

bool AllPeersHaveColumnC(const std::vector<tablet::TabletPeerPtr>& peers, bool expected) {
  return std::all_of(peers.begin(), peers.end(), [expected](const auto& peer) {
    return (peer->tablet_metadata()->schema()->find_column("c") != Schema::kColumnNotFound) ==
           expected;
  });
}

bool HasChangeMetadataOpInFlight(const tablet::TabletPeer& peer, int64_t after_index) {
  std::vector<consensus::OperationStatusPB> ops;
  peer.GetInFlightOperations(tablet::Operation::NO_TRACE_TXNS, &ops);
  return std::any_of(ops.begin(), ops.end(), [after_index](const auto& op) {
    return op.operation_type() == consensus::OperationType::CHANGE_METADATA_OP &&
           op.op_id().index() > after_index;
  });
}

void SetRejectMode(
    const std::vector<consensus::RaftConsensusPtr>& consensuses, consensus::RejectMode mode) {
  for (const auto& consensus : consensuses) {
    consensus->TEST_RejectMode(mode);
  }
}

}  // namespace

// A CHANGE_METADATA_OP without use_mvcc is not MVCC-tracked, so the leader's safe time can pass its
// hybrid time before the op is majority replicated. A GetChanges call in that window returns that
// safe time, and the next call must still apply the op to the cached schema. Followers that reject
// appends but ack heartbeats hold the op uncommitted while the leader keeps its lease.
void CDCSDKConsistentStreamTest::TestSchemaChangeBelowRequestSafeTime(
    SchemaChangeBelowSafeTime change, TransactionalDdl transactional_ddl) {
  // As for an op created by an older leader or with the flag off.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_change_metadata_use_mvcc) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) =
      transactional_ddl.get();
  ToggleDDLMode(/* use_legacy = */ !transactional_ddl);
  // A leader move would let the old leader's followers commit the op without the window.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_OK(SetUpWithParams(3, 1, false));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (a int PRIMARY KEY, b int, d int) SPLIT INTO 1 TABLETS"));
  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  const auto tablet_id = tablets[0].tablet_id();
  const auto tablet_peers = ASSERT_RESULT(ListTabletPeers(test_cluster(), tablet_id));
  ASSERT_EQ(tablet_peers.size(), 3);

  // ALL makes the before image of an UPDATE carry every column of the cached schema.
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream(
      CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT, CDCCheckpointType::EXPLICIT, CDCRecordType::ALL));

  const std::string ddl = change == SchemaChangeBelowSafeTime::kRenameColumn
                              ? "ALTER TABLE t1 RENAME COLUMN b TO c"
                              : "ALTER TABLE t1 ADD COLUMN c int";
  // Without transactional DDL, a rename commits; the ADD COLUMN fails and DDL atomicity rolls it
  // back. With transactional DDL, both run in a block that is rolled back.
  const bool rolled_back =
      transactional_ddl || change == SchemaChangeBelowSafeTime::kRolledBackAddColumn;
  const std::string changed_column = rolled_back ? "b" : "c";

  auto ddl_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  auto* sync_point = SyncPoint::GetInstance();
  std::vector<consensus::RaftConsensusPtr> followers;
  CountDownLatch release_rollback_alter(1);
  CountDownLatch release_resent_alter(1);
  TestThreadHolder thread_holder;
  auto cleanup = ScopeExit([&] {
    SetRejectMode(followers, consensus::RejectMode::kNone);
    release_rollback_alter.CountDown();
    release_resent_alter.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  // Streaming a row caches the original schema in the producer.
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 1, 1)"));
  auto changes = GetAllPendingChangesFromCdc(
      stream_id, tablets, /* cp = */ nullptr, /* tablet_idx = */ 0, /* safe_hybrid_time = */ -1,
      /* wal_segment_index = */ 0, /* expected_records_count = */ 1);
  ASSERT_EQ(changes.record_count[1], 1);

  if (rolled_back) {
    // The master resends a rollback alter that it still sees pending, which holding the followers
    // makes likely. The resent op would land after the window and repair the cached schema.
    sync_point->SetCallBack(
        "CatalogManager::YsqlDdlTxnCompleteCallback:NoTxnIdOnTable",
        [&release_resent_alter](void*) { release_resent_alter.Wait(); });
    if (!transactional_ddl) {
      // The failed ALTER rolls back right away; hold the rollback alter until the window.
      sync_point->SetCallBack(
          "CatalogManager::YsqlDdlTxnAlterTableHelper:SendAlterTableRequestInternal",
          [&release_rollback_alter](void*) { release_rollback_alter.Wait(); });
    }
    sync_point->EnableProcessing();
    if (transactional_ddl) {
      ASSERT_OK(ddl_conn.Execute("BEGIN"));
      ASSERT_OK(ddl_conn.Execute(ddl));
    } else {
      thread_holder.AddThreadFunctor([&ddl_conn, &ddl] {
        ASSERT_OK(ddl_conn.Execute("SET yb_test_fail_next_ddl = 1"));
        ASSERT_NOK(ddl_conn.Execute(ddl));
      });
    }
    // Polling while the forward op replicates could hit the same window and skip it.
    ASSERT_OK(WaitFor(
        [&] { return AllPeersHaveColumnC(tablet_peers, true); },
        MonoDelta::FromSeconds(30 * kTimeMultiplier), "Forward schema change applied"));
    changes = GetAllPendingChangesFromCdc(
        stream_id, tablets, &changes.checkpoint, /* tablet_idx = */ 0, changes.safe_hybrid_time,
        /* wal_segment_index = */ 0, /* expected_records_count = */ 1);
    ASSERT_EQ(changes.record_count[0], 1);
  }

  auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(test_cluster(), tablet_id));
  auto leader_consensus = ASSERT_RESULT(leader_peer->GetRaftConsensus());
  for (const auto& peer : tablet_peers) {
    if (peer != leader_peer) {
      followers.push_back(ASSERT_RESULT(peer->GetRaftConsensus()));
    }
  }
  const auto last_index_before_window = leader_consensus->GetLastReceivedOpId().index;
  SetRejectMode(followers, consensus::RejectMode::kNonEmpty);
  if (!rolled_back) {
    thread_holder.AddThreadFunctor([&ddl_conn, &ddl] { ASSERT_OK(ddl_conn.Execute(ddl)); });
  } else if (transactional_ddl) {
    thread_holder.AddThreadFunctor([&ddl_conn] { ASSERT_OK(ddl_conn.Execute("ROLLBACK")); });
  } else {
    release_rollback_alter.CountDown();
  }
  ASSERT_OK(WaitFor(
      [&] { return HasChangeMetadataOpInFlight(*leader_peer, last_index_before_window); },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Schema change op appended on the leader"));

  auto held_resp = ASSERT_RESULT(GetChangesFromCDC(
      stream_id, tablets, &changes.checkpoint, /* tablet_idx = */ 0, changes.safe_hybrid_time,
      /* wal_segment_index = */ 0, /* populate_checkpoint = */ true, /* should_retry = */ false));
  SetRejectMode(followers, consensus::RejectMode::kNone);
  ASSERT_OK(WaitFor(
      [&] { return AllPeersHaveColumnC(tablet_peers, !rolled_back); },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Schema change applied"));

  ASSERT_OK(conn.Execute("UPDATE t1 SET d = 2 WHERE a = 1"));
  changes = GetAllPendingChangesFromCdc(
      stream_id, tablets, &held_resp.cdc_sdk_checkpoint(), /* tablet_idx = */ 0,
      held_resp.safe_hybrid_time(), /* wal_segment_index = */ 0, /* expected_records_count = */ 1);
  ASSERT_EQ(changes.record_count[2], 1);
  for (const auto& record : changes.records) {
    if (record.row_message().op() == RowMessage::UPDATE) {
      ASSERT_NO_FATALS(CheckRecordTuples(
          record, {"a", "d", changed_column}, {"a", changed_column, "d"}));
    }
  }
}

TEST_F(CDCSDKConsistentStreamTest, TestRenameColumnBelowRequestSafeTimeLegacyDdl) {
  TestSchemaChangeBelowRequestSafeTime(
      SchemaChangeBelowSafeTime::kRenameColumn, TransactionalDdl::kFalse);
}

TEST_F(CDCSDKConsistentStreamTest, TestRenameColumnBelowRequestSafeTimeTransactionalDdl) {
  TestSchemaChangeBelowRequestSafeTime(
      SchemaChangeBelowSafeTime::kRenameColumn, TransactionalDdl::kTrue);
}

TEST_F(CDCSDKConsistentStreamTest, TestRolledBackAddColumnBelowRequestSafeTimeLegacyDdl) {
  TestSchemaChangeBelowRequestSafeTime(
      SchemaChangeBelowSafeTime::kRolledBackAddColumn, TransactionalDdl::kFalse);
}

TEST_F(CDCSDKConsistentStreamTest, TestRolledBackAddColumnBelowRequestSafeTimeTransactionalDdl) {
  TestSchemaChangeBelowRequestSafeTime(
      SchemaChangeBelowSafeTime::kRolledBackAddColumn, TransactionalDdl::kTrue);
}

TEST_F(CDCSDKConsistentStreamTest, TestPartialTxnResumeWithOutOfOrderApply) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 10;
  auto tablets = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());
  auto tablet_peer = ASSERT_RESULT(GetLeaderPeerForTablet(test_cluster(), tablets[0].tablet_id()));
  auto* participant = ASSERT_RESULT(tablet_peer->shared_tablet())->transaction_participant();

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table SELECT i, i FROM generate_series(1, 15) i"));
  const auto txn1_id = ASSERT_RESULT(TransactionIdFromString(
      ASSERT_RESULT(conn.FetchRow<std::string>("SELECT yb_get_current_transaction()::text"))));

  CountDownLatch txn1_apply_held(1), release_txn1_apply(1);
  std::atomic<bool> force_have_more_messages{false};
  SyncPointScope sync_point;
  auto release_on_exit = ScopeExit([&] { release_txn1_apply.CountDown(); });
  sync_point->SetCallBack("TransactionParticipant::HandleApplying", [&](void* arg) {
    auto* operation = static_cast<tablet::UpdateTxnOperation*>(arg);
    if (operation->request()->transaction_id() == txn1_id.AsSlice()) {
      txn1_apply_held.CountDown();
      release_txn1_apply.WaitFor(MonoDelta::FromSeconds(60));
    }
  });
  sync_point->SetCallBack("GetConsistentWALRecords::AfterReadOps", [&](void* arg) {
    auto* read_ops = static_cast<consensus::ReadOpsResult*>(arg);
    if (!read_ops->messages.empty() && force_have_more_messages.exchange(false)) {
      read_ops->have_more_messages = consensus::HaveMoreMessages::kTrue;
    }
  });
  sync_point->EnableProcessing();

  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_TRUE(txn1_apply_held.WaitFor(MonoDelta::FromSeconds(30)));
  ASSERT_OK(WriteRowsHelper(101, 104, &test_cluster_, true));
  ASSERT_OK(WaitFor(
      [&] { return participant->GetNumRunningTransactions() == 1; }, MonoDelta::FromSeconds(30),
      "Wait for txn 2 to apply"));
  release_txn1_apply.CountDown();
  ASSERT_OK(WaitFor(
      [&] { return participant->GetNumRunningTransactions() == 0; }, MonoDelta::FromSeconds(30),
      "Wait for txn 1 to apply"));

  auto resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  ASSERT_NE(resp.cdc_sdk_checkpoint().write_id(), 0);
  force_have_more_messages = true;

  auto rest = GetAllPendingChangesFromCdc(
      stream_id, tablets, &resp.cdc_sdk_checkpoint(), 0, resp.safe_hybrid_time(),
      resp.wal_segment_index(), /* expected_records_count = */ 1);
  ASSERT_FALSE(force_have_more_messages);
  for (const auto& record : resp.cdc_sdk_proto_records()) {
    UpdateRecordCount(record, rest.record_count);
  }
  ASSERT_EQ(rest.record_count[1], 18);
}

// While a write waits to commit, GetChanges waits for it in PeerMessageQueue. The wait must not
// poll queue_lock_ in a tight loop: the commit path needs the same lock, and starving it costs the
// leader its lease. Once the write commits, GetChanges must return the records already committed
// instead of an empty "try again" response.
TEST_F(CDCSDKConsistentStreamTest, TestGetChangesDoesNotSpinAndMakesProgressOnPendingCommit) {
  // A 1 ms poll allows about 1000 reads per second; a tight loop does orders of magnitude more.
  constexpr int64_t kMaxCommitIndexReadsPerSecond = 5000;

  auto tablets = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  const auto& tablet_id = tablets[0].tablet_id();
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());
  ASSERT_OK(WriteRows(0, 1, &test_cluster_));

  // Hold the commit of the next write after it is majority replicated.
  CountDownLatch commit_held(1), release_commit(1);
  std::atomic<bool> hold_commit{true};
  std::atomic<int64_t> commit_index_reads{0};
  SyncPointScope sync_point;
  sync_point->SetCallBack("RaftConsensus::UpdateMajorityReplicated::Start", [&](void* arg) {
    if (*static_cast<TabletId*>(arg) == tablet_id && hold_commit.exchange(false)) {
      commit_held.CountDown();
      release_commit.WaitFor(MonoDelta::FromSeconds(60));
    }
  });
  sync_point->SetCallBack(
      "PeerMessageQueue::GetCommittedAndMajorityReplicatedIndex", [&](void* arg) {
        if (*static_cast<TabletId*>(arg) == tablet_id) {
          ++commit_index_reads;
        }
      });
  sync_point->EnableProcessing();

  GetChangesResponsePB change_resp;
  TestThreadHolder thread_holder;

  auto release_on_exit = ScopeExit([&] { release_commit.CountDown(); });
  thread_holder.AddThreadFunctor([this] { ASSERT_OK(WriteRows(1, 2, &test_cluster_)); });
  ASSERT_TRUE(commit_held.WaitFor(MonoDelta::FromSeconds(30)));

  thread_holder.AddThreadFunctor(
      [&] { change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets)); });
  ASSERT_OK(WaitFor(
      [&] { return commit_index_reads > 0; }, MonoDelta::FromSeconds(30),
      "GetChanges reads the commit index"));

  // GetChanges cannot finish while the write is held, so it spends this second waiting for it.
  const int64_t reads_before = commit_index_reads;
  SleepFor(MonoDelta::FromSeconds(1));
  ASSERT_LT(commit_index_reads - reads_before, kMaxCommitIndexReadsPerSecond);

  release_commit.CountDown();
  thread_holder.JoinAll();

  int record_count[8] = {};
  for (const auto& record : change_resp.cdc_sdk_proto_records()) {
    UpdateRecordCount(record, record_count);
  }
  // Only the first row: the held write committed after the response's safe time was computed.
  ASSERT_EQ(record_count[1], 1);

  // The held write comes in the next GetChanges call.
  change_resp = ASSERT_RESULT(GetChangesFromCDC(
      stream_id, tablets, &change_resp.cdc_sdk_checkpoint(), 0, change_resp.safe_hybrid_time(),
      change_resp.wal_segment_index()));
  std::fill(std::begin(record_count), std::end(record_count), 0);
  for (const auto& record : change_resp.cdc_sdk_proto_records()) {
    UpdateRecordCount(record, record_count);
  }
  ASSERT_EQ(record_count[1], 1);
}

// A WAL segment can roll over before its last op commits. GetChanges reading that closed segment
// waits for the op to commit, and that wait must not poll queue_lock_ in a tight loop either.
TEST_F(CDCSDKConsistentStreamTest, TestGetChangesDoesNotSpinOnClosedSegmentPendingCommit) {
  // A 1 ms poll allows about 1000 reads per second; a tight loop does orders of magnitude more.
  constexpr int64_t kMaxCommitIndexReadsPerSecond = 5000;

  auto tablets = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  const auto& tablet_id = tablets[0].tablet_id();
  auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(test_cluster(), tablet_id));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());
  ASSERT_OK(WriteRows(0, 1, &test_cluster_));

  // Hold the commit of the next write after it is majority replicated.
  CountDownLatch commit_held(1), release_commit(1);
  std::atomic<bool> hold_commit{true};
  std::atomic<int64_t> commit_index_reads{0};
  SyncPointScope sync_point;
  sync_point->SetCallBack("RaftConsensus::UpdateMajorityReplicated::Start", [&](void* arg) {
    if (*static_cast<TabletId*>(arg) == tablet_id && hold_commit.exchange(false)) {
      commit_held.CountDown();
      release_commit.WaitFor(MonoDelta::FromSeconds(60));
    }
  });
  sync_point->SetCallBack(
      "PeerMessageQueue::GetCommittedAndMajorityReplicatedIndex", [&](void* arg) {
        if (*static_cast<TabletId*>(arg) == tablet_id) {
          ++commit_index_reads;
        }
      });
  sync_point->EnableProcessing();

  GetAllPendingChangesResponse changes;
  TestThreadHolder thread_holder;

  auto release_on_exit = ScopeExit([&] { release_commit.CountDown(); });
  thread_holder.AddThreadFunctor([this] { ASSERT_OK(WriteRows(1, 2, &test_cluster_)); });
  ASSERT_TRUE(commit_held.WaitFor(MonoDelta::FromSeconds(30)));

  // The closed segment now ends with the held write, which is not committed.
  ASSERT_OK(leader_peer->log()->AllocateSegmentAndRollOver());

  thread_holder.AddThreadFunctor([&] {
    changes = GetAllPendingChangesFromCdc(
        stream_id, tablets, /* cp = */ nullptr, /* tablet_idx = */ 0,
        /* safe_hybrid_time = */ -1, /* wal_segment_index = */ 0,
        /* expected_records_count = */ 6);
  });
  ASSERT_OK(WaitFor(
      [&] { return commit_index_reads > 0; }, MonoDelta::FromSeconds(30),
      "GetChanges reads the commit index"));

  // GetChanges cannot read the closed segment while the write is held, so it spends this second
  // waiting for it.
  const int64_t reads_before = commit_index_reads;
  SleepFor(MonoDelta::FromSeconds(1));
  ASSERT_LT(commit_index_reads - reads_before, kMaxCommitIndexReadsPerSecond);

  release_commit.CountDown();
  thread_holder.JoinAll();

  // Both rows arrive once the held write commits.
  ASSERT_EQ(changes.record_count[1], 2);
}

// Under heavy writes, new ops keep committing while GetChanges reads the WAL in batches. The read
// must stop at the ops its safe time can cover instead of chasing new commits until the deadline,
// which would return an empty response.
TEST_F(CDCSDKConsistentStreamTest, TestGetChangesDoesNotChaseNewCommits) {
  constexpr int kNumRows = 10;

  auto tablets = ASSERT_RESULT(SetUpWithOneTablet(1, 1, false));
  const auto& tablet_id = tablets[0].tablet_id();
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStream());
  ASSERT_OK(WriteRows(0, kNumRows, &test_cluster_));

  // Read one op per batch, so that the read takes many passes.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 1;

  // Commit a new row every time GetChanges reads the commit index.
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  std::atomic<bool> write_on_read{true};
  int next_row = kNumRows;
  SyncPointScope sync_point;
  sync_point->SetCallBack(
      "PeerMessageQueue::GetCommittedAndMajorityReplicatedIndex", [&](void* arg) {
        if (*static_cast<TabletId*>(arg) == tablet_id && write_on_read) {
          ASSERT_OK(WriteRowsWithConn(next_row, next_row + 1, &test_cluster_, &conn));
          ++next_row;
        }
      });
  sync_point->EnableProcessing();

  auto change_resp = ASSERT_RESULT(GetChangesFromCDC(stream_id, tablets));
  write_on_read = false;

  int record_count[8] = {};
  for (const auto& record : change_resp.cdc_sdk_proto_records()) {
    UpdateRecordCount(record, record_count);
  }
  // Rows written during the call commit after its safe time, so only the earlier rows ship.
  ASSERT_EQ(record_count[1], kNumRows);
}

}  // namespace cdc
}  // namespace yb
