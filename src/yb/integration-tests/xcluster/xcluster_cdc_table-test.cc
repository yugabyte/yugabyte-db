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

// The CDC table pollers run in the xCluster consumer of a tserver, beside its xCluster pollers.
// These tests run both on a pair of universes under DB-scoped xCluster replication.

#include <limits>
#include <string>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/xcluster_types.h"

#include "yb/client/client.h"
#include "yb/client/table.h"
#include "yb/client/yb_table_name.h"

#include "yb/integration-tests/xcluster/xcluster_ysql_test_base.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_replication.pb.h"

#include "yb/tserver/cdc_table_poller.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/xcluster_consumer.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"

DECLARE_bool(TEST_cdcsdk_enable_cdc_table);
DECLARE_bool(TEST_cdc_table_output_client_fail_writes);
DECLARE_uint64(TEST_pg_auth_key);
DECLARE_bool(ysql_yb_enable_replication_slot_consumption);
DECLARE_bool(yb_enable_cdc_consistent_snapshot_streams);

using namespace std::chrono_literals;

namespace yb {

namespace {

const MonoDelta kTimeout = 60s * kTimeMultiplier;

}  // namespace

class XClusterCdcTableTest : public XClusterYsqlTestBase {
 public:
  void SetUp() override {
    XClusterYsqlTestBase::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_cdc_table) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_consumption) = true;
    // The master creates the CDC table through the postgres of some tserver, and only one
    // tserver of a mini cluster runs postgres. With the same auth key, every tserver can connect
    // to that one.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_auth_key) =
        RandomUniformInt<uint64_t>(1, std::numeric_limits<uint64_t>::max());
  }

  const std::string& DbName(const std::string& db_name) {
    return db_name.empty() ? namespace_name : db_name;
  }

  // A slot on the database, the test database if none is given, and a publication of all its
  // tables. The slot creates the CDC table, and the tables of the publications of the database are
  // the ones polled.
  Status CreateSlot(Cluster& cluster, const std::string& db_name = "") {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(DbName(db_name)));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
    return ResultToStatus(conn.Fetch(
        "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'pgoutput', false)"));
  }

  Result<int64_t> CountCdcTableRows(Cluster& cluster, const std::string& db_name = "") {
    auto conn = VERIFY_RESULT(cluster.ConnectToDB(DbName(db_name)));
    return conn.FetchRow<int64_t>(
        Format("SELECT count(*) FROM $0", master::kPgYbCdcChangesTableName));
  }

  Status WaitForCdcTableRows(
      Cluster& cluster, int64_t expected, const std::string& db_name = "") {
    int64_t count = 0;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          count = VERIFY_RESULT(CountCdcTableRows(cluster, db_name));
          return count >= expected;
        },
        kTimeout, Format("Wait for $0 rows in the CDC table", expected)));
    SCHECK_EQ(count, expected, IllegalState, "Unexpected number of rows in the CDC table");
    return Status::OK();
  }

  Result<bool> HasCdcTable(Cluster& cluster) {
    return cluster.client_->TableExists(client::YBTableName(
        YQL_DATABASE_PGSQL, namespace_name, master::kPgYbCdcChangesTableName));
  }

  std::vector<tserver::XClusterConsumer*> Consumers(Cluster& cluster) {
    std::vector<tserver::XClusterConsumer*> result;
    for (const auto& mini_ts : cluster.mini_cluster_->mini_tablet_servers()) {
      if (auto* consumer = mini_ts->server()->GetXClusterConsumer()) {
        result.push_back(static_cast<tserver::XClusterConsumer*>(consumer));
      }
    }
    return result;
  }

  size_t NumCdcTablePollers(Cluster& cluster) {
    size_t result = 0;
    for (auto* consumer : Consumers(cluster)) {
      for (const auto& poller : consumer->TEST_ListPollers()) {
        result += dynamic_cast<tserver::CdcTablePoller*>(poller.get()) != nullptr;
      }
    }
    return result;
  }

  Result<size_t> NumProducerTablets() {
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(producer_client()->GetTabletsFromTableId(producer_table_->id(), 0, &tablets));
    return tablets.size();
  }

  size_t NumPollerStats(Cluster& cluster) {
    size_t result = 0;
    for (auto* consumer : Consumers(cluster)) {
      result += consumer->GetPollerStats().size();
    }
    return result;
  }

  struct FailureCounts {
    int64_t xcluster_apply = 0;
    int64_t xcluster_poll = 0;
    int64_t cdc_table_apply = 0;
  };

  FailureCounts GetFailureCounts(Cluster& cluster) {
    FailureCounts result;
    for (auto* consumer : Consumers(cluster)) {
      result.xcluster_apply += consumer->TEST_metric_apply_failure_count()->value();
      result.xcluster_poll += consumer->TEST_metric_poll_failure_count()->value();
      result.cdc_table_apply += consumer->cdc_table_poller_metrics().apply_failures->value();
    }
    return result;
  }

  Status SetUpReplication() {
    RETURN_NOT_OK(SetUpClusters());
    // In automatic mode the master always reports that a bootstrap is required.
    RETURN_NOT_OK(CheckpointReplicationGroup(
        kReplicationGroupId, /*require_no_bootstrap_needed=*/!UseAutomaticMode()));
    return CreateReplicationFromCheckpoint();
  }

  Status InsertAndVerify(uint32_t start, uint32_t end) {
    RETURN_NOT_OK(InsertRowsInProducer(start, end));
    RETURN_NOT_OK(WaitForSafeTimeToAdvanceToNow());
    return VerifyWrittenRecords();
  }
};

class XClusterCdcTableAutomaticModeTest : public XClusterCdcTableTest {
 public:
  bool UseAutomaticMode() override { return true; }
};

// A slot on a database of an xCluster target that is not replicated: its CDC table pollers run in
// the same xCluster consumer as the xCluster pollers, but neither show in the xCluster poller stats
// nor count in the xCluster failure counters, and xCluster keeps up while they fail. A slot on the
// replicated database is DISABLED_TargetWithSlotOnReplicatedDatabase.
TEST_F(XClusterCdcTableTest, TargetWithSlot) {
  constexpr auto kLocalDb = "local_db";
  ASSERT_OK(SetUpReplication());
  {
    auto conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name));
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kLocalDb));
  }
  auto conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(kLocalDb));
  ASSERT_OK(conn.Execute("CREATE TABLE local_t (id INT PRIMARY KEY)"));
  ASSERT_OK(CreateSlot(consumer_cluster_, kLocalDb));
  auto insert_local = [&conn](int start, int end) {
    return conn.ExecuteFormat(
        "INSERT INTO local_t SELECT i FROM generate_series($0, $1) i", start, end - 1);
  };

  // The replication group gained nothing from the slot.
  auto replication_info = ASSERT_RESULT(GetUniverseReplicationInfo(consumer_cluster_));
  ASSERT_EQ(replication_info.entry().tables_size(), 1);

  ASSERT_OK(InsertAndVerify(0, 50));
  ASSERT_OK(insert_local(0, 50));
  ASSERT_OK(WaitForCdcTableRows(consumer_cluster_, 50, kLocalDb));
  ASSERT_GT(NumCdcTablePollers(consumer_cluster_), 0);
  // One xCluster poller per producer tablet.
  ASSERT_EQ(NumPollerStats(consumer_cluster_), ASSERT_RESULT(NumProducerTablets()));

  const auto before = GetFailureCounts(consumer_cluster_);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_output_client_fail_writes) = true;
  ASSERT_OK(insert_local(50, 100));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return GetFailureCounts(consumer_cluster_).cdc_table_apply > before.cdc_table_apply;
      },
      kTimeout, "Wait for a failed write to the CDC table"));
  // xCluster kept up while the CDC table pollers failed, and did not count their failures.
  ASSERT_OK(InsertAndVerify(50, 150));
  const auto after = GetFailureCounts(consumer_cluster_);
  ASSERT_EQ(after.xcluster_apply, before.xcluster_apply);
  ASSERT_EQ(after.xcluster_poll, before.xcluster_poll);
  ASSERT_EQ(ASSERT_RESULT(CountCdcTableRows(consumer_cluster_, kLocalDb)), 50);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_output_client_fail_writes) = false;
  ASSERT_OK(WaitForCdcTableRows(consumer_cluster_, 100, kLocalDb));
}

// A slot on the replicated database of the target: the writes that xCluster applies are changes of
// the target's table like any other.
// DISABLED: the CDCSDK GetChanges of a target tablet fails with a Corruption status, "Unexpected
// end of key when decoding document key", on the writes that xCluster applies, so no row of the
// replicated table reaches the target's CDC table.
TEST_F(XClusterCdcTableTest, DISABLED_TargetWithSlotOnReplicatedDatabase) {
  ASSERT_OK(SetUpReplication());
  ASSERT_OK(CreateSlot(consumer_cluster_));
  auto replication_info = ASSERT_RESULT(GetUniverseReplicationInfo(consumer_cluster_));
  ASSERT_EQ(replication_info.entry().tables_size(), 1);

  ASSERT_OK(InsertAndVerify(0, 50));
  ASSERT_OK(WaitForCdcTableRows(consumer_cluster_, 50));
  ASSERT_OK(InsertAndVerify(50, 100));
  ASSERT_OK(WaitForCdcTableRows(consumer_cluster_, 100));
}

// A slot on a database that is the source of xCluster replication: its CDC table is not replicated.
TEST_F(XClusterCdcTableTest, SourceWithSlot) {
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(CreateSlot(producer_cluster_));
  ASSERT_TRUE(ASSERT_RESULT(HasCdcTable(producer_cluster_)));

  // Setup would not find a CDC table on the target if the replication group had one.
  ASSERT_OK(CheckpointReplicationGroup());
  ASSERT_OK(CreateReplicationFromCheckpoint());
  auto replication_info = ASSERT_RESULT(GetUniverseReplicationInfo(consumer_cluster_));
  ASSERT_EQ(replication_info.entry().tables_size(), 1);

  ASSERT_OK(InsertAndVerify(0, 50));
  ASSERT_OK(WaitForCdcTableRows(producer_cluster_, 50));
  ASSERT_FALSE(ASSERT_RESULT(HasCdcTable(consumer_cluster_)));
}

// Under automatic DDL mode the master's CREATE TABLE of the CDC table on the source is captured
// like any other DDL and run on the target, which gets a CDC table of its own. The table stays out
// of the replication group, so no row of the source's CDC table reaches the target's.
TEST_F(XClusterCdcTableAutomaticModeTest, SourceWithSlot) {
  ASSERT_OK(SetUpReplication());
  ASSERT_OK(CreateSlot(producer_cluster_));

  // Waits for the DDL queue of the target as well, and so for the CREATE TABLE.
  ASSERT_OK(InsertAndVerify(0, 50));
  ASSERT_OK(WaitForCdcTableRows(producer_cluster_, 50));
  auto replication_info = ASSERT_RESULT(GetUniverseReplicationInfo(consumer_cluster_));
  ASSERT_EQ(replication_info.entry().tables_size(), 1 + OverheadStreamsCount());
  ASSERT_TRUE(ASSERT_RESULT(HasCdcTable(consumer_cluster_)));
  ASSERT_EQ(ASSERT_RESULT(CountCdcTableRows(consumer_cluster_)), 0);

  ASSERT_OK(InsertAndVerify(50, 100));
  ASSERT_OK(WaitForCdcTableRows(producer_cluster_, 100));
  ASSERT_EQ(ASSERT_RESULT(CountCdcTableRows(consumer_cluster_)), 0);
}

// A slot on the replicated database of an automatic mode target.
// DISABLED: creating the slot runs the master's CREATE TABLE of the CDC table on the target, which
// refuses every DDL that its DDL queue handler does not run, so the slot creation fails with "DDL
// operations are forbidden on a database that is the target of automatic mode xCluster
// replication". Without TEST_cdcsdk_enable_cdc_table, creating a slot runs no DDL. Once the slot
// can be created, its pollers also hit the Corruption of
// DISABLED_TargetWithSlotOnReplicatedDatabase.
TEST_F(XClusterCdcTableAutomaticModeTest, DISABLED_TargetWithSlot) {
  ASSERT_OK(SetUpReplication());
  auto conn = ASSERT_RESULT(consumer_cluster_.ConnectToDB(namespace_name));
  // Without a publication, which the target refuses as a DDL too.
  ASSERT_OK(conn.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('test_slot', 'pgoutput', false)"));
  ASSERT_TRUE(ASSERT_RESULT(HasCdcTable(consumer_cluster_)));
  ASSERT_OK(InsertAndVerify(0, 50));
}

// The CDC table pollers run under this replication group id, which xCluster does not accept.
TEST_F(XClusterCdcTableTest, GroupNamedCdcTable) {
  ASSERT_OK(SetUpClusters());
  ASSERT_OK(CheckpointReplicationGroup(xcluster::kCdcTableReplicationGroupId));
  ASSERT_NOK_STR_CONTAINS(
      CreateReplicationFromCheckpoint(
          /* target_master_addresses= */ {}, xcluster::kCdcTableReplicationGroupId),
      "reserved for the CDC table");
}

// With the CDC table off, an xCluster target runs no CDC table poller and polls nothing for it.
TEST_F(XClusterCdcTableTest, FlagOff) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_cdc_table) = false;
  ASSERT_OK(SetUpReplication());
  ASSERT_OK(InsertAndVerify(0, 50));

  const auto consumers = Consumers(consumer_cluster_);
  ASSERT_FALSE(consumers.empty());
  for (auto* consumer : consumers) {
    ASSERT_EQ(consumer->cdc_table_registry_version(), 0);
    google::protobuf::RepeatedPtrField<cdc::CdcTableSplitReportPB> reports;
    consumer->FillCdcTableSplitReports(&reports);
    ASSERT_TRUE(reports.empty());
  }
  ASSERT_EQ(NumCdcTablePollers(consumer_cluster_), 0);
  ASSERT_EQ(NumPollerStats(consumer_cluster_), ASSERT_RESULT(NumProducerTablets()));
}

}  // namespace yb
