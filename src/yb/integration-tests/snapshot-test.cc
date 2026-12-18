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
#include <atomic>
#include <future>
#include <optional>

#include <gtest/gtest.h>

#include "yb/client/ql-dml-test-base.h"
#include "yb/client/session.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table_handle.h"
#include "yb/client/transaction.h"
#include "yb/client/transaction_manager.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/ql_value.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/consensus_frontier.h"

#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/cluster_verifier.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/test_workload.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"

#include "yb/master/async_snapshot_tasks.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master.h"
#include "yb/master/master_backup.proxy.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_snapshot_coordinator.h"
#include "yb/master/master_types.pb.h"
#include "yb/master/mini_master.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/outbound_call.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/server/hybrid_clock.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"

#include "yb/tools/yb-admin_util.h"

#include "yb/tserver/backup.proxy.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_admin.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/cast.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/format.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/pb_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"

using namespace std::literals;

DECLARE_bool(TEST_enable_remote_bootstrap);
DECLARE_bool(TEST_pause_rbs_before_download_wal);
DECLARE_bool(enable_async_snapshot_directory_cleanup);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_ysql);
DECLARE_bool(flush_rocksdb_on_shutdown);
DECLARE_bool(snapshot_create_flush_before_submit);
DECLARE_bool(snapshot_postpone_apply_for_flush);
DECLARE_bool(TEST_enable_sync_points);
DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(snapshot_preflush_timeout_ms);
DECLARE_int32(tablet_flush_concurrency);
DECLARE_int32(tablet_flush_max_outstanding);
DECLARE_uint64(log_segment_size_bytes);
DECLARE_int32(log_min_seconds_to_retain);
DECLARE_uint64(snapshot_coordinator_cleanup_delay_ms);
DECLARE_uint64(snapshot_coordinator_poll_interval_ms);
DECLARE_uint32(default_snapshot_retention_hours);
DECLARE_bool(TEST_pause_after_tombstoning_snapshot);
DECLARE_bool(TEST_tablet_verify_flushed_frontier_after_modifying);
DECLARE_bool(TEST_treat_hours_as_milliseconds_for_snapshot_expiry);
DECLARE_bool(TEST_fail_tserver_snapshot_op);
DECLARE_int32(unresponsive_ts_rpc_retry_limit);

METRIC_DECLARE_gauge_uint64(tablet_flush_active);

namespace yb {

using std::shared_ptr;
using std::unique_ptr;
using std::set;
using std::vector;
using std::string;

using google::protobuf::RepeatedPtrField;

using client::YBTableName;
using master::MasterBackupProxy;
using master::SysRowEntry;
using master::SysRowEntryType;
using master::BackupRowEntryPB;
using master::TableInfo;
using rpc::Messenger;
using rpc::MessengerBuilder;
using rpc::RpcController;
using tablet::TabletPeer;
using tserver::MiniTabletServer;

using master::CreateSnapshotRequestPB;
using master::CreateSnapshotResponsePB;
using master::IdPairPB;
using master::ImportSnapshotMetaRequestPB;
using master::ImportSnapshotMetaResponsePB;
using master::ImportSnapshotMetaResponsePB_TableMetaPB;
using master::IsCreateTableDoneRequestPB;
using master::IsCreateTableDoneResponsePB;
using master::ListSnapshotsRequestPB;
using master::ListSnapshotsResponsePB;
using master::ListSnapshotRestorationsRequestPB;
using master::ListSnapshotRestorationsResponsePB;
using master::RestoreSnapshotRequestPB;
using master::RestoreSnapshotResponsePB;
using master::SnapshotInfoPB;
using master::SysNamespaceEntryPB;
using master::SysTablesEntryPB;
using master::SysSnapshotEntryPB;
using master::TableIdentifierPB;

const YBTableName kTableName(YQL_DATABASE_CQL, "my_keyspace", "snapshot_test_table");

template <typename MiniClusterType>
class SnapshotTestBase : public YBMiniClusterTestBase<MiniClusterType> {
 protected:
  virtual void SetupCluster() = 0;

  void SetUp() override {
    YBMiniClusterTestBase<MiniClusterType>::SetUp();

    SetupCluster();

    messenger_ = ASSERT_RESULT(MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    rpc::ProxyCache proxy_cache(messenger_.get());
    const auto rpc_addr = ASSERT_RESULT(cluster_->GetLeaderMasterBoundRpcAddr());
    proxy_ddl_.reset(new master::MasterDdlProxy(&proxy_cache, rpc_addr));
    proxy_backup_.reset(new MasterBackupProxy(&proxy_cache, rpc_addr));

    // Connect to the cluster.
    client_ = ASSERT_RESULT(cluster_->CreateClient());
  }

  void DoTearDown() override {
    Result<bool> exist = client_->TableExists(kTableName);
    ASSERT_OK(exist);

    if (exist.get()) {
      ASSERT_OK(client_->DeleteTable(kTableName));
    }

    client_.reset();

    messenger_->Shutdown();

    YBMiniClusterTestBase<MiniClusterType>::DoTearDown();
  }

  TestYcqlWorkload CreateDefaultWorkload() {
    auto cluster = cluster_.get();
    TestYcqlWorkload workload(cluster);
    workload.set_table_name(kTableName);
    workload.set_sequential_write(true);
    workload.set_insert_failures_allowed(false);
    workload.set_num_write_threads(1);
    workload.set_write_batch_size(10);
    return workload;
  }

  TestYcqlWorkload SetupWorkload() {
    auto workload = CreateDefaultWorkload();
    workload.Setup();
    return workload;
  }

  using YBMiniClusterTestBase<MiniClusterType>::cluster_;
  std::unique_ptr<Messenger> messenger_;
  unique_ptr<MasterBackupProxy> proxy_backup_;
  unique_ptr<master::MasterDdlProxy> proxy_ddl_;
  RpcController controller_;
  std::unique_ptr<client::YBClient> client_;
};

class SnapshotTest : public SnapshotTestBase<MiniCluster> {
 public:
  void SetupCluster() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 5;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablet_verify_flushed_frontier_after_modifying) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;

    MiniClusterOptions opts;
    opts.num_tablet_servers = 3;
    cluster_.reset(new MiniCluster(opts));
    ASSERT_OK(cluster_->Start());
  }

  RpcController* ResetAndGetController() {
    controller_.Reset();
    controller_.set_timeout(10s);
    return &controller_;
  }

  // Setup returns once each tablet has elected a leader, but that leader may not be ready yet.
  Result<MiniTabletServer*> WaitForReadyLeader(const TabletId& tablet_id) {
    RETURN_NOT_OK(WaitUntilTabletHasLeader(
        cluster_.get(), tablet_id, CoarseMonoClock::Now() + 30s * kTimeMultiplier,
        RequireLeaderIsReady::kTrue));
    auto* leader = GetLeaderForTablet(cluster_.get(), tablet_id);
    SCHECK_NOTNULL(leader);
    return leader;
  }

  // Reads the lease status on another thread, since the call waits for the Raft lock. Returns
  // nullopt if it does not return within timeout.
  std::optional<consensus::LeaderLeaseStatus> TryGetLeaderLeaseStatus(
      TestThreadHolder& threads, const std::shared_ptr<consensus::RaftConsensus>& consensus,
      MonoDelta timeout) {
    auto result = std::make_shared<std::atomic<int>>(-1);
    threads.AddThreadFunctor([consensus, result] {
      result->store(std::to_underlying(consensus->GetLeaderLeaseStatusIfLeader(nullptr)));
    });
    if (!WaitFor([&result] { return result->load() >= 0; }, timeout, "Lease status").ok()) {
      return std::nullopt;
    }
    return static_cast<consensus::LeaderLeaseStatus>(result->load());
  }

  uint64_t ActiveFlushes(MiniTabletServer* server) {
    return server->server()->metric_entity()
        ->FindOrNull<AtomicGauge<uint64_t>>(METRIC_tablet_flush_active)->value();
  }

  Result<tserver::TabletSnapshotOpResponsePB> CreateTabletSnapshot(
      MiniTabletServer* leader, const TabletId& tablet_id, const TxnSnapshotId& snapshot_id) {
    tserver::TabletSnapshotOpRequestPB request;
    request.set_dest_uuid(leader->server()->permanent_uuid());
    request.set_operation(tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET);
    request.add_tablet_id(tablet_id);
    request.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());
    tserver::TabletSnapshotOpResponsePB response;
    tserver::TabletServerBackupServiceProxy proxy(
        &client_->proxy_cache(), HostPort::FromBoundEndpoint(leader->bound_rpc_addr()));
    RpcController controller;
    controller.set_timeout(10s);
    RETURN_NOT_OK(proxy.TabletSnapshotOp(request, &response, &controller));
    return response;
  }

  Status CheckAllSnapshots(
      const std::map<TxnSnapshotId, SysSnapshotEntryPB::State>& snapshot_info) {
    ListSnapshotsRequestPB list_req;
    ListSnapshotsResponsePB list_resp;

    LOG(INFO) << "Requested available snapshots.";
    RETURN_NOT_OK(proxy_backup_->ListSnapshots(list_req, &list_resp, ResetAndGetController()));

    SCOPED_TRACE(list_resp.DebugString());
    SCHECK(!list_resp.has_error(), IllegalState, "Expected response without error");

    LOG(INFO) << "Number of snapshots: " << list_resp.snapshots_size();
    SCHECK_EQ(list_resp.snapshots_size(), snapshot_info.size(), IllegalState,
              "Wrong number of snapshots");

    for (int i = 0; i < list_resp.snapshots_size(); ++i) {
      LOG(INFO) << "Snapshot " << i << ": " << list_resp.snapshots(i).DebugString();
      auto id = VERIFY_RESULT(FullyDecodeTxnSnapshotId(list_resp.snapshots(i).id()));

      auto it = snapshot_info.find(id);
      SCHECK(it != snapshot_info.end(), IllegalState,
          Format("Found unexpected snapshot $0 in response", id.ToString()));
      SCHECK_EQ(list_resp.snapshots(i).entry().state(), it->second, IllegalState,
          Format("Wrong state for snapshot $0", id));
    }
    return Status::OK();
  }

  template <typename THandler>
  Status WaitTillComplete(const string& handler_name, THandler handler, MonoDelta timeout = 30s) {
    return LoggedWaitFor(handler, timeout, handler_name, 100ms, 1.5);
  }

  Status WaitForSnapshotOpDone(
      const string& op_name, const TxnSnapshotId& snapshot_id, MonoDelta timeout = 30s) {
    return WaitTillComplete(
        op_name,
        [this, &snapshot_id, &op_name]() -> Result<bool> {
          ListSnapshotsRequestPB list_req;
          ListSnapshotsResponsePB list_resp;
          list_req.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());

          Status s = proxy_backup_->ListSnapshots(
              list_req, &list_resp, ResetAndGetController());
          if (s.ok() && list_resp.has_error()) {
            s = StatusFromPB(list_resp.error().status());
          }
          if (op_name == "IsSnapshotDeleted" && !s.ok() && s.IsNotFound()) {
            return true;
          }
          RETURN_NOT_OK(s);
          SCHECK_FORMAT(list_resp.snapshots_size() == 1, IllegalState,
              "Wrong number of snapshots: ", list_resp.snapshots_size());
          if (op_name == "IsSnapshotDeleted") {
            return list_resp.snapshots(0).entry().state() == SysSnapshotEntryPB::DELETED;
          }
          return list_resp.snapshots(0).entry().state() == SysSnapshotEntryPB::COMPLETE;
        }, timeout);
  }

  Status WaitForSnapshotRestorationDone(const TxnSnapshotRestorationId& restoration_id) {
    return WaitTillComplete(
        "IsRestorationDone",
        [this, &restoration_id]() -> Result<bool> {
          SCHECK(restoration_id, InvalidArgument, "Invalid restoration id");
          ListSnapshotRestorationsRequestPB list_req;
          ListSnapshotRestorationsResponsePB list_resp;
          list_req.set_restoration_id(restoration_id.data(), restoration_id.size());

          RETURN_NOT_OK(proxy_backup_->ListSnapshotRestorations(
              list_req, &list_resp, ResetAndGetController()));
          if (list_resp.has_status()) {
            auto status = StatusFromPB(list_resp.status());
            // If master is not yet ready, just wait and try another one.
            if (status.IsServiceUnavailable()) {
              return false;
            }
            RETURN_NOT_OK(status);
          }
          SCHECK_FORMAT(list_resp.restorations_size() == 1, IllegalState,
              "Wrong number of restorations: ", list_resp.restorations_size());
          return list_resp.restorations(0).entry().state() == SysSnapshotEntryPB::RESTORED;
        });
  }

  Status WaitForCreateTableDone(const YBTableName& table_name) {
    return WaitTillComplete(
        "IsCreateTableDone",
        [this, &table_name]() -> Result<bool> {
          IsCreateTableDoneRequestPB req;
          IsCreateTableDoneResponsePB resp;
          table_name.SetIntoTableIdentifierPB(req.mutable_table());

          RETURN_NOT_OK(proxy_ddl_->IsCreateTableDone(req, &resp, ResetAndGetController()));
          SCHECK(!resp.has_error(), IllegalState, "Expected response without error");
          SCHECK(resp.has_done(), IllegalState, "Response must have 'done'");
          return resp.done();
        });
  }

  TxnSnapshotId CreateSnapshot(
      const vector<YBTableName>& table_names,
      std::optional<int32_t> retention_duration_hours = std::nullopt,
      std::optional<bool> imported = std::nullopt) {
    CreateSnapshotRequestPB req;
    CreateSnapshotResponsePB resp;
    for (const auto& table_name : table_names) {
      TableIdentifierPB* const table = req.mutable_tables()->Add();
      table->set_table_name(table_name.table_name());
      table->mutable_namespace_()->set_name(table_name.namespace_name());
    }
    if (retention_duration_hours) {
      req.set_retention_duration_hours(*retention_duration_hours);
    }
    if (imported) {
      req.set_imported(*imported);
    }

    // Check the request.
    EXPECT_OK(proxy_backup_->CreateSnapshot(req, &resp, ResetAndGetController()));

    // Check the response.
    SCOPED_TRACE(resp.DebugString());
    EXPECT_FALSE(resp.has_error());
    EXPECT_TRUE(resp.has_snapshot_id());
    const auto snapshot_id = EXPECT_RESULT(FullyDecodeTxnSnapshotId(resp.snapshot_id()));

    LOG(INFO) << "Started snapshot creation: ID=" << snapshot_id;

    // Check the snapshot creation is complete.
    EXPECT_OK(WaitForSnapshotOpDone("IsCreateSnapshotDone", snapshot_id));

    EXPECT_OK(CheckAllSnapshots({{ snapshot_id, SysSnapshotEntryPB::COMPLETE }}));

    return snapshot_id;
  }

  TxnSnapshotId CreateSnapshot(
      std::optional<int32_t> retention_duration_hours = std::nullopt,
      std::optional<bool> imported = std::nullopt) {
    return CreateSnapshot({kTableName}, retention_duration_hours, imported);
  }

  Status DeleteSnapshot(const TxnSnapshotId& snapshot_id) {
    master::DeleteSnapshotResponsePB resp;
    auto s = client_->DeleteSnapshot(snapshot_id, &resp);
    if (s.ok() && resp.has_error()) {
      s = StatusFromPB(resp.error().status());
    }
    return s;
  }

  Result<TxnSnapshotRestorationId> RestoreSnapshot(const TxnSnapshotId& snapshot_id) {
    RestoreSnapshotRequestPB req;
    RestoreSnapshotResponsePB resp;
    req.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());
    RETURN_NOT_OK(proxy_backup_->RestoreSnapshot(req, &resp, ResetAndGetController()));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return TryFullyDecodeTxnSnapshotRestorationId(resp.restoration_id());
  }

  Status DeleteSnapshotAndWait(const TxnSnapshotId& snapshot_id) {
    RETURN_NOT_OK(DeleteSnapshot(snapshot_id));
    LOG(INFO) << "Started snapshot deletion " << snapshot_id;
    return WaitForSnapshotOpDone("IsSnapshotDeleted", snapshot_id);
  }

  void VerifySnapshotFiles(const TxnSnapshotId& snapshot_id) {
    std::unordered_map<TabletId, OpId> last_tablet_op;

    size_t max_tablets = 0;
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      MiniTabletServer* const ts = cluster_->mini_tablet_server(i);
      auto ts_tablet_peers = ts->server()->tablet_manager()->GetTabletPeers();
      max_tablets = std::max(max_tablets, ts_tablet_peers.size());
      for (const auto& tablet_peer : ts_tablet_peers) {
        EXPECT_OK(tablet_peer->WaitUntilConsensusRunning(15s));
        last_tablet_op[tablet_peer->tablet_id()].MakeAtLeast(
            CHECK_RESULT(tablet_peer->GetConsensus())->GetLastReceivedOpId());
      }
    }

    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      MiniTabletServer* ts = cluster_->mini_tablet_server(i);
      auto predicate = [max_tablets, ts]() {
        return ts->server()->tablet_manager()->GetTabletPeers().size() >= max_tablets;
      };
      ASSERT_OK(WaitFor(predicate, 15s, "Wait for peers to be up"));
    }

    // Check snapshot files existence.
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      MiniTabletServer* const ts = cluster_->mini_tablet_server(i);
      auto ts_tablet_peers = ts->server()->tablet_manager()->GetTabletPeers();
      SCOPED_TRACE(Format("TServer: $0", i));

      // Iterate through all available tablets (on this TabletServer), because there is
      // only one table here (testtb). And snapshot was created for this table.
      for (const auto& tablet_peer : ts_tablet_peers) {
        SCOPED_TRACE(Format("Tablet: $0", tablet_peer->tablet_id()));
        auto last_op_id = last_tablet_op[tablet_peer->tablet_id()];
        ASSERT_OK(WaitFor([tablet_peer, last_op_id]() {
            EXPECT_OK(tablet_peer->WaitUntilConsensusRunning(15s));
            return CHECK_RESULT(tablet_peer->GetConsensus())->GetLastCommittedOpId() >= last_op_id;
          },
          15s,
          "Wait for op id commit"
        ));
        FsManager* const fs = tablet_peer->tablet_metadata()->fs_manager();
        const auto rocksdb_dir = tablet_peer->tablet_metadata()->rocksdb_dir();
        const auto top_snapshots_dir = tablet_peer->tablet_metadata()->snapshots_dir();
        const auto snapshot_dir = JoinPathSegments(top_snapshots_dir, snapshot_id.ToString());

        LOG(INFO) << "Checking tablet snapshot folder: " << snapshot_dir;
        ASSERT_TRUE(fs->Exists(rocksdb_dir));
        ASSERT_TRUE(fs->Exists(top_snapshots_dir));
        ASSERT_TRUE(fs->Exists(snapshot_dir));
        // Check existence of snapshot files:
        auto list = ASSERT_RESULT(fs->ListDir(snapshot_dir));
        ASSERT_TRUE(std::find(list.begin(), list.end(), "CURRENT") != list.end());
        bool has_manifest = false;
        for (const auto& file : list) {
          SCOPED_TRACE("File: " + file);
          if (file.find("MANIFEST-") == 0) {
            has_manifest = true;
          }
          if (file.find(".sst") != std::string::npos) {
            auto snapshot_path = JoinPathSegments(snapshot_dir, file);
            auto rocksdb_path = JoinPathSegments(rocksdb_dir, file);
            auto snapshot_inode = ASSERT_RESULT(fs->env()->GetFileINode(snapshot_path));
            auto rocksdb_inode = ASSERT_RESULT(fs->env()->GetFileINode(rocksdb_path));
            ASSERT_EQ(snapshot_inode, rocksdb_inode);
            LOG(INFO) << "Snapshot: " << snapshot_path << " vs " << rocksdb_path
                      << ", inode: " << snapshot_inode << " vs " << rocksdb_inode;
          }
        }
        ASSERT_TRUE(has_manifest);
      }
    }
  }

  Status TableHidden(const TableId& table_id) {
    LOG(INFO) << "Verifying table is hidden";
    // Check that the table is hidden on the master.
    auto master_leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    auto table = VERIFY_RESULT(master_leader->catalog_manager_impl().FindTableById(table_id));
    LOG(INFO) << "Table info " << table->id();
    if (!VERIFY_RESULT(table->AreAllTabletsHidden())) {
      return STATUS_FORMAT(IllegalState, "Tablets of table $0 not hidden on master", table_id);
    }
    if (!table->LockForRead()->is_hidden()) {
      return STATUS_FORMAT(IllegalState, "Table $0 not hidden on master", table_id);
    }

    // Check that the table is hidden on the tservers.
    for (auto ts : cluster_->mini_tablet_servers()) {
      auto ts_tablet_peers = ts->server()->tablet_manager()->GetTabletPeers();

      // Iterate through all available tablets (on this TabletServer).
      for (std::shared_ptr<TabletPeer>& tablet_peer : ts_tablet_peers) {
        if (tablet_peer->tablet_metadata()->table_id() == table_id &&
            !tablet_peer->tablet_metadata()->hidden()) {
          return STATUS_FORMAT(
              IllegalState, "Tablet $0 of table $1 not hidden on tserver $2",
              tablet_peer->tablet_id(), table_id, ts->server()->permanent_uuid());
        }
      }
    }
    return Status::OK();
  }

  Result<bool> IsTableDropped(const TableId& table_id) {
    LOG(INFO) << "Verifying table is dropped";
    // Check that the table is dropped on the master.
    auto master_leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    auto result = master_leader->catalog_manager_impl().FindTableById(table_id);
    if (result.ok()) {
      const auto& table = *result;
      LOG(INFO) << "Table info " << table;
      if (!VERIFY_RESULT(table->AreAllTabletsDeleted())) {
        return false;
      }
      if (!table->LockForRead()->is_deleted()) {
        return false;
      }
    } else if (!result.status().IsNotFound()) {
      return result.status();
    }

    // Check that the table is deleted on the tservers.
    for (auto ts : cluster_->mini_tablet_servers()) {
      auto ts_tablet_peers = ts->server()->tablet_manager()->GetTabletPeers();
      for (const auto& peer : ts_tablet_peers) {
        if (peer->tablet_metadata()->table_id() == table_id) {
          LOG(INFO) << "Tablet peer " << peer->tablet_id() << " is not yet deleted";
          return false;
        }
      }
    }
    return true;
  }

  Status SnapshotCoversTablets(
      const TxnSnapshotId& snapshot_id, const TableId& table_id) {
    auto master_leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    auto table = VERIFY_RESULT(master_leader->catalog_manager_impl().GetTableById(table_id));
    auto tablets = VERIFY_RESULT(table->GetTabletsIncludeInactive());
    auto* coordinator = down_cast<master::MasterSnapshotCoordinator*>(
        &master_leader->master()->snapshot_coordinator());
    for (const auto& tablet : tablets) {
      if (!coordinator->TEST_IsTabletCoveredBySnapshot(tablet->id(), snapshot_id)) {
        return STATUS_FORMAT(
            IllegalState, "Snapshot $0 does not cover tablet $1", snapshot_id, tablet->id());
      }
    }
    return Status::OK();
  }
};

class SnapshotExternalMiniClusterTest : public SnapshotTestBase<ExternalMiniCluster> {
 protected:
  void SetupCluster() override {
    ExternalMiniClusterOptions opts;
    opts.num_tablet_servers = 3;

    for (const auto& tserver_flag :
         {
             "--log_min_seconds_to_retain=5",
             "--xcluster_checkpoint_max_staleness_secs=0",
             "--TEST_tablet_verify_flushed_frontier_after_modifying=true",
             "--enable_ysql=false",
         }) {
      opts.extra_tserver_flags.push_back(tserver_flag);
    }

    cluster_.reset(new ExternalMiniCluster(opts));
    ASSERT_OK(cluster_->Start());
  }
};

TEST_F(SnapshotTest, CreateSnapshot) {
  SetupWorkload(); // Used to create table

  // Check tablet folders before the snapshot creation.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    MiniTabletServer* const ts = cluster_->mini_tablet_server(i);
    auto ts_tablet_peers = ts->server()->tablet_manager()->GetTabletPeers();

    // Iterate through all available tablets (on this TabletServer).
    // There is only one table here (testtb).
    for (std::shared_ptr<TabletPeer>& tablet_peer : ts_tablet_peers) {
      FsManager* const fs = tablet_peer->tablet_metadata()->fs_manager();
      const string rocksdb_dir = tablet_peer->tablet_metadata()->rocksdb_dir();
      const string top_snapshots_dir = tablet_peer->tablet_metadata()->snapshots_dir();

      ASSERT_TRUE(fs->Exists(rocksdb_dir));
      ASSERT_TRUE(fs->Exists(top_snapshots_dir));
    }
  }

  ASSERT_OK(CheckAllSnapshots({}));

  // Check CreateSnapshot().
  const auto snapshot_id = CreateSnapshot();

  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));

  ASSERT_OK(cluster_->RestartSync());
}

TEST_F(SnapshotTest, PreflushDoesNotBlockReplication) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_preflush_timeout_ms) = 20000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  auto last_tablet = ASSERT_RESULT(peers.back()->shared_tablet());
  CountDownLatch flushed(3), release_others(1), release_last(1), others_released(2);
  std::atomic<bool> submitted{false};
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("TabletFlusher::Flushed", [&](void* arg) {
    auto* tablet = static_cast<tablet::Tablet*>(arg);
    if (tablet->tablet_id() != tablet_id) {
      return;
    }
    flushed.CountDown();
    if (tablet == last_tablet.get()) {
      release_last.Wait();
    } else {
      release_others.Wait();
      others_released.CountDown();
    }
  });
  sync->SetCallBack("SnapshotPreflush::BeforeSubmit", [&](void*) {
    submitted.store(true, std::memory_order_release);
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    release_others.CountDown();
    release_last.CountDown();
    workload.StopAndJoin();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  TxnSnapshotId snapshot_id;
  threads.AddThreadFunctor([&] { snapshot_id = CreateSnapshot(); });
  ASSERT_TRUE(flushed.WaitFor(10s));
  ASSERT_FALSE(submitted.load(std::memory_order_acquire));
  std::vector<int64_t> applied_before;
  for (const auto& peer : peers) {
    applied_before.push_back(ASSERT_RESULT(peer->GetConsensus())->GetLastAppliedOpId().index);
  }
  // Hold completion after the physical flush, so this tests replication independence rather
  // than how many writes RocksDB can buffer with its disk progress artificially stopped.
  workload.Start();
  workload.WaitInserted(100);
  workload.StopAndJoin();
  for (size_t i = 0; i != peers.size(); ++i) {
    auto consensus = ASSERT_RESULT(peers[i]->GetConsensus());
    ASSERT_OK(WaitFor([&] {
      return consensus->GetLastAppliedOpId().index > applied_before[i];
    }, 5s, "Replica applies writes during snapshot preflight"));
  }
  release_others.CountDown();
  ASSERT_TRUE(others_released.WaitFor(5s));
  ASSERT_FALSE(submitted.load(std::memory_order_acquire));
  release_last.CountDown();
  threads.JoinAll();
  ASSERT_TRUE(submitted.load(std::memory_order_acquire));
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));
}

// Before a replica applies a snapshot operation, it flushes the tablet in the background. A long
// flush must not hold the tablet's Raft lock: the leader would stop extending its lease and
// replicating writes.
TEST_F(SnapshotTest, LongFlushDoesNotBlockLeader) {
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  const auto peers =
      ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  ASSERT_OK(ResultToStatus(WaitForReadyLeader(tablet_id)));
  const auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  const auto leader_tablet = ASSERT_RESULT(leader_peer->shared_tablet());
  const auto leader_consensus = ASSERT_RESULT(leader_peer->GetRaftConsensus());

  client::SnapshotFlushInterceptor interceptor(leader_tablet.get());
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    interceptor.Release();
    workload.StopAndJoin();
    threads.JoinAll();
  });
  TxnSnapshotId snapshot_id;
  threads.AddThreadFunctor([&] { snapshot_id = CreateSnapshot(); });
  ASSERT_OK(interceptor.WaitIntercepted(10s * kTimeMultiplier));

  // Longer than the leader lease, so the lease must have been extended during the flush.
  SleepFor(FLAGS_leader_lease_duration_ms * 2ms);
  ASSERT_EQ(TryGetLeaderLeaseStatus(threads, leader_consensus, 5s),
            consensus::LeaderLeaseStatus::HAS_LEASE);
  // Other flushes of the tablet do not wait for the held one.
  ASSERT_OK(cluster_->FlushTablets());

  std::vector<int64_t> applied_before;
  for (const auto& peer : peers) {
    applied_before.push_back(ASSERT_RESULT(peer->GetConsensus())->GetLastAppliedOpId().index);
  }
  // Clients get their writes acknowledged only after the leader applies them, so watch the
  // followers, which apply what the majority replicated.
  workload.Start();
  for (size_t i = 0; i != peers.size(); ++i) {
    if (peers[i] == leader_peer) {
      continue;
    }
    auto consensus = ASSERT_RESULT(peers[i]->GetConsensus());
    ASSERT_OK(WaitFor([&] {
      return consensus->GetLastAppliedOpId().index > applied_before[i];
    }, 10s * kTimeMultiplier, "Follower applies writes during the leader's snapshot flush"));
  }
  const auto leader_applied_before =
      applied_before[std::find(peers.begin(), peers.end(), leader_peer) - peers.begin()];
  ASSERT_EQ(leader_consensus->GetLastAppliedOpId().index, leader_applied_before)
      << "Leader applied past the postponed snapshot operation";

  interceptor.Release();
  ASSERT_OK(WaitFor([&] {
    return leader_consensus->GetLastAppliedOpId().index > leader_applied_before;
  }, 10s * kTimeMultiplier, "Leader applies after the flush"));
  workload.StopAndJoin();
  threads.JoinAll();
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));
  ASSERT_OK(WaitAllReplicasSynchronizedWithLeader(
      cluster_.get(), 10s * kTimeMultiplier, RequireLeaderIsReady::kTrue, WaitForApplied::kTrue));
}

// With snapshot_postpone_apply_for_flush off, the leader does not postpone a snapshot operation,
// and its apply flushes the tablet while holding the Raft lock.
TEST_F(SnapshotTest, PostponeApplyForFlushOff) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_postpone_apply_for_flush) = false;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  const auto peers =
      ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  const auto tablet_id = peers.front()->tablet_id();
  ASSERT_OK(ResultToStatus(WaitForReadyLeader(tablet_id)));
  const auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  const auto leader_tablet = ASSERT_RESULT(leader_peer->shared_tablet());
  const auto leader_consensus = ASSERT_RESULT(leader_peer->GetRaftConsensus());

  RegexWaiterLogSink leader_postponed(Format(
      ".*P $0 .*Postpone applying SNAPSHOT_OP.*", leader_peer->permanent_uuid()));
  client::SnapshotFlushInterceptor interceptor(leader_tablet.get());
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    interceptor.Release();
    threads.JoinAll();
  });
  TxnSnapshotId snapshot_id;
  threads.AddThreadFunctor([&] { snapshot_id = CreateSnapshot(); });
  ASSERT_OK(interceptor.WaitIntercepted(10s * kTimeMultiplier));
  ASSERT_EQ(TryGetLeaderLeaseStatus(threads, leader_consensus, 1s), std::nullopt)
      << "Raft lock is not held during the snapshot flush";
  interceptor.Release();
  threads.JoinAll();
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));
  ASSERT_FALSE(leader_postponed.IsEventOccurred()) << "Leader postponed the snapshot operation";
}

TEST_F(SnapshotTest, UnavailablePreflushReplicaDoesNotBlockQuorumWrites) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_preflush_timeout_ms) = 1000;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(tablet_id));
  auto* follower = cluster_->mini_tablet_server(leader == cluster_->mini_tablet_server(0) ? 1 : 0);
  follower->Shutdown();
  auto restart = ScopeExit([&] {
    workload.StopAndJoin();
    ASSERT_OK(follower->RestartStoppedServer());
    ASSERT_OK(follower->WaitStarted());
  });
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  workload.Start();
  const auto response = ASSERT_RESULT(CreateTabletSnapshot(leader, tablet_id, snapshot_id));
  ASSERT_TRUE(response.has_error());
  // A follower failure must remain retryable, not report that the leader's tablet disappeared.
  ASSERT_NE(response.error().code(), tserver::TabletServerErrorPB::TABLET_NOT_FOUND);
  workload.WaitInserted(100);
  workload.StopAndJoin();
  const auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  const auto snapshot_dir = JoinPathSegments(
      leader_peer->tablet_metadata()->snapshots_dir(), snapshot_id.ToString());
  ASSERT_FALSE(leader_peer->tablet_metadata()->fs_manager()->env()->FileExists(snapshot_dir));
}

TEST_F(SnapshotTest, SameTermMembershipChangeRejectsPreflight) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(tablet_id));
  auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  auto consensus = ASSERT_RESULT(leader_peer->GetConsensus());
  const auto original_term = consensus->LeaderTerm();
  const auto follower = *std::find_if(peers.begin(), peers.end(), [&](const auto& peer) {
    return peer != leader_peer;
  });
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  Result<tserver::TabletSnapshotOpResponsePB> response = STATUS(IllegalState, "Not sent");
  CountDownLatch ready(1), release(1);
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("SnapshotPreflush::BeforeSubmit", [&](void*) {
    ready.CountDown();
    release.Wait();
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  auto cleanup = ScopeExit([&] {
    release.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  threads.AddThreadFunctor([&] {
    response = CreateTabletSnapshot(leader, tablet_id, snapshot_id);
  });
  ASSERT_TRUE(ready.WaitFor(5s));
  consensus::ChangeConfigRequestPB change;
  change.set_tablet_id(tablet_id);
  change.set_type(consensus::REMOVE_SERVER);
  change.mutable_server()->set_permanent_uuid(follower->permanent_uuid());
  std::optional<tserver::TabletServerErrorPB::Code> error;
  auto changed = std::make_shared<std::promise<Status>>();
  auto changed_future = changed->get_future();
  ASSERT_OK(consensus->ChangeConfig(change,
      [changed](const Status& status) { changed->set_value(status); }, &error));
  ASSERT_EQ(changed_future.wait_for(5s), std::future_status::ready);
  ASSERT_OK(changed_future.get());
  ASSERT_EQ(consensus->LeaderTerm(), original_term);
  release.CountDown();
  threads.JoinAll();
  const auto reply = ASSERT_RESULT(std::move(response));
  ASSERT_TRUE(reply.has_error());
  const auto status = StatusFromPB(reply.error().status());
  ASSERT_TRUE(status.IsTryAgain()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "configuration changed");
  ASSERT_FALSE(leader_peer->tablet_metadata()->fs_manager()->env()->FileExists(JoinPathSegments(
      leader_peer->tablet_metadata()->snapshots_dir(), snapshot_id.ToString())));
  // The attempt failed after admission; its local flush slot must not leak.
  ASSERT_OK(WaitFor([&] { return ActiveFlushes(leader) == 0; }, 5s, "Leader flush slot released"));
}

// Local flush admission is part of preflight admission: a leader without a free local flush slot
// rejects the request before any follower is asked to flush.
TEST_F(SnapshotTest, LocalFlushCapacityRejectsBeforeFollowerFlush) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  // Written directly, so the > snapshot_preflush_concurrency validator does not apply.
  const auto saved_capacity = FLAGS_tablet_flush_max_outstanding;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_flush_max_outstanding) = 1;
  auto restore_capacity = ScopeExit([saved_capacity] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_flush_max_outstanding) = saved_capacity;
  });
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(2);
  workload.Setup();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 6);
  const auto snapshot_tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(snapshot_tablet_id));
  // Occupy the leader's only flush slot with a different tablet hosted on the same server.
  tablet::TabletPtr other;
  for (const auto& peer : peers) {
    if (peer->tablet_id() != snapshot_tablet_id &&
        peer->permanent_uuid() == leader->server()->permanent_uuid()) {
      other = ASSERT_RESULT(peer->shared_tablet());
    }
  }
  ASSERT_NE(other, nullptr);
  CountDownLatch flushed(1), release(1);
  std::atomic<int> snapshot_tablet_flushes{0};
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("TabletFlusher::Flushed", [&](void* arg) {
    auto* tablet = static_cast<tablet::Tablet*>(arg);
    if (tablet == other.get()) {
      flushed.CountDown();
      release.Wait();
    } else if (tablet->tablet_id() == snapshot_tablet_id) {
      snapshot_tablet_flushes.fetch_add(1, std::memory_order_acq_rel);
    }
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  Status admin_status;
  auto cleanup = ScopeExit([&] {
    release.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  threads.AddThreadFunctor([&] {
    tserver::TabletServerAdminServiceProxy proxy(
        &client_->proxy_cache(), HostPort::FromBoundEndpoint(leader->bound_rpc_addr()));
    tserver::FlushTabletsRequestPB request;
    request.set_dest_uuid(leader->server()->permanent_uuid());
    request.add_tablet_ids(other->tablet_id());
    tserver::FlushTabletsResponsePB response;
    RpcController controller;
    controller.set_timeout(30s);
    admin_status = proxy.FlushTablets(request, &response, &controller);
    if (admin_status.ok() && response.has_error()) {
      admin_status = StatusFromPB(response.error().status());
    }
  });
  ASSERT_TRUE(flushed.WaitFor(10s));
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  // Overload surfaces as an RPC-level busy error, which the master's task layer retries.
  const auto rejected = CreateTabletSnapshot(leader, snapshot_tablet_id, snapshot_id);
  ASSERT_NOK(rejected);
  ASSERT_EQ(rpc::RpcError(rejected.status()), rpc::ErrorStatusPB::ERROR_SERVER_TOO_BUSY)
      << rejected.status();
  ASSERT_STR_CONTAINS(rejected.status().ToString(), "Tablet flush capacity exhausted");
  ASSERT_EQ(snapshot_tablet_flushes.load(std::memory_order_acquire), 0);
  release.CountDown();
  threads.JoinAll();
  ASSERT_OK(admin_status);
  const auto retry = ASSERT_RESULT(CreateTabletSnapshot(leader, snapshot_tablet_id, snapshot_id));
  ASSERT_FALSE(retry.has_error()) << retry.DebugString();
  ASSERT_EQ(snapshot_tablet_flushes.load(std::memory_order_acquire), 3);
}

// Follower legs of a preflight run on the receiver's preflight lane, so a follower whose admin
// flush workers are all held by bulk flushes still completes the snapshot within its budget.
TEST_F(SnapshotTest, FollowerAdminFlushesDoNotDelayPreflight) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  const auto saved_timeout = FLAGS_snapshot_preflush_timeout_ms;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_preflush_timeout_ms) = 5000;
  auto restore_timeout = ScopeExit([saved_timeout] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_preflush_timeout_ms) = saved_timeout;
  });
  const auto num_admin_workers = static_cast<size_t>(FLAGS_tablet_flush_concurrency);
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(static_cast<int>(num_admin_workers + 1));
  workload.Setup();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3 * (num_admin_workers + 1));
  const auto snapshot_tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(snapshot_tablet_id));
  auto* follower = cluster_->mini_tablet_server(leader == cluster_->mini_tablet_server(0) ? 1 : 0);
  // Every other tablet has a replica on the follower; hold one admin flush per worker there.
  std::vector<tablet::TabletPtr> held;
  for (const auto& peer : peers) {
    if (peer->tablet_id() != snapshot_tablet_id &&
        peer->permanent_uuid() == follower->server()->permanent_uuid()) {
      held.push_back(ASSERT_RESULT(peer->shared_tablet()));
    }
  }
  ASSERT_EQ(held.size(), num_admin_workers);
  CountDownLatch flushed(num_admin_workers), release(1);
  auto* sync = SyncPoint::GetInstance();
  sync->SetCallBack("TabletFlusher::Flushed", [&](void* arg) {
    auto* tablet = static_cast<tablet::Tablet*>(arg);
    if (std::find_if(held.begin(), held.end(),
                     [tablet](const auto& t) { return t.get() == tablet; }) != held.end()) {
      flushed.CountDown();
      release.Wait();
    }
  });
  sync->EnableProcessing();
  TestThreadHolder threads;
  std::vector<Status> admin_statuses(held.size());
  auto cleanup = ScopeExit([&] {
    release.CountDown();
    threads.JoinAll();
    sync->DisableProcessing();
    sync->ClearAllCallBacks();
  });
  for (size_t i = 0; i != held.size(); ++i) {
    threads.AddThreadFunctor([&, i] {
      tserver::TabletServerAdminServiceProxy proxy(
          &client_->proxy_cache(), HostPort::FromBoundEndpoint(follower->bound_rpc_addr()));
      tserver::FlushTabletsRequestPB request;
      request.set_dest_uuid(follower->server()->permanent_uuid());
      request.add_tablet_ids(held[i]->tablet_id());
      tserver::FlushTabletsResponsePB response;
      RpcController controller;
      controller.set_timeout(60s);
      admin_statuses[i] = proxy.FlushTablets(request, &response, &controller);
      if (admin_statuses[i].ok() && response.has_error()) {
        admin_statuses[i] = StatusFromPB(response.error().status());
      }
    });
  }
  ASSERT_TRUE(flushed.WaitFor(30s));
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  const auto reply = ASSERT_RESULT(CreateTabletSnapshot(leader, snapshot_tablet_id, snapshot_id));
  ASSERT_FALSE(reply.has_error()) << reply.DebugString();
  release.CountDown();
  threads.JoinAll();
  for (const auto& status : admin_statuses) {
    ASSERT_OK(status);
  }
}

// Every captured replica must flush, so a peer still being remote bootstrapped delays snapshot
// creation until it is running; the error stays retryable for the master.
TEST_F(SnapshotTest, BootstrappingPeerDelaysPreflight) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  const auto kTimeout = 30s * kTimeMultiplier;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  workload.Start();
  workload.WaitInserted(100);
  workload.StopAndJoin();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(tablet_id));
  ASSERT_OK(cluster_->AddTabletServer());
  auto* joining = cluster_->mini_tablet_server(3);
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  auto* leader_details = ts_map[leader->server()->permanent_uuid()].get();
  auto* joining_details = ts_map[joining->server()->permanent_uuid()].get();
  ASSERT_NE(leader_details, nullptr);
  ASSERT_NE(joining_details, nullptr);
  // Four replicas of an RF3 table would fail the fixture's cluster verification and hide the
  // real failure, so drop the table however this test ends.
  auto drop_table = ScopeExit([this] {
    ASSERT_OK(client_->DeleteTable(kTableName, /* wait = */ true));
  });
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = true;
  auto unpause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = false;
  });
  ASSERT_OK(itest::AddServer(
      leader_details, tablet_id, joining_details, consensus::PeerMemberType::PRE_VOTER,
      std::nullopt, kTimeout));
  // The joining peer is registered while copying data, so it cannot serve a flush yet.
  ASSERT_OK(WaitFor([&] {
    return joining->server()->tablet_manager()->GetTablet(tablet_id).ok();
  }, kTimeout, "Bootstrapping peer registered"));
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  const auto reply = ASSERT_RESULT(CreateTabletSnapshot(leader, tablet_id, snapshot_id));
  ASSERT_TRUE(reply.has_error());
  const auto status = StatusFromPB(reply.error().status());
  ASSERT_TRUE(status.IsTryAgain()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "Snapshot preflush on replica");
  // The joining peer answers with TABLET_NOT_FOUND; the leader must not forward that code, which
  // the master treats as terminal.
  ASSERT_NE(reply.error().code(), tserver::TabletServerErrorPB::TABLET_NOT_FOUND);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_rbs_before_download_wal) = false;
  ASSERT_OK(itest::WaitUntilCommittedConfigNumVotersIs(4, leader_details, tablet_id, kTimeout));
  ASSERT_OK(WaitFor([&] {
    auto peer = joining->server()->tablet_manager()->GetTablet(tablet_id);
    return peer.ok() && (**peer).state() == tablet::RUNNING;
  }, kTimeout, "Joined peer running"));
  const auto retry = ASSERT_RESULT(CreateTabletSnapshot(leader, tablet_id, snapshot_id));
  ASSERT_FALSE(retry.has_error()) << retry.DebugString();
}

TEST_F(SnapshotTest, MissingFollowerTabletIsRetryable) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_create_flush_before_submit) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto workload = CreateDefaultWorkload();
  workload.set_num_tablets(1);
  workload.Setup();
  const auto peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  ASSERT_EQ(peers.size(), 3);
  const auto tablet_id = peers.front()->tablet_id();
  auto* leader = ASSERT_RESULT(WaitForReadyLeader(tablet_id));
  auto* follower = cluster_->mini_tablet_server(leader == cluster_->mini_tablet_server(0) ? 1 : 0);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_remote_bootstrap) = false;
  auto restore_bootstrap = ScopeExit([&] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_remote_bootstrap) = true;
  });
  std::optional<tserver::TabletServerErrorPB::Code> error;
  ASSERT_OK(follower->server()->tablet_manager()->DeleteTablet(
      tablet_id, tablet::TABLET_DATA_DELETED, tablet::ShouldAbortActiveTransactions::kFalse,
      std::nullopt, false, false, &error));
  // Verify the follower's actual wire response, rather than simulating a transport failure.
  tserver::TabletServerAdminServiceProxy proxy(
      &client_->proxy_cache(), HostPort::FromBoundEndpoint(follower->bound_rpc_addr()));
  tserver::FlushTabletsRequestPB request;
  request.set_dest_uuid(follower->server()->permanent_uuid());
  request.add_tablet_ids(tablet_id);
  tserver::FlushTabletsResponsePB response;
  RpcController controller;
  controller.set_timeout(5s);
  ASSERT_OK(proxy.FlushTablets(request, &response, &controller));
  ASSERT_TRUE(response.has_error());
  ASSERT_EQ(response.error().code(), tserver::TabletServerErrorPB::TABLET_NOT_FOUND);
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  const auto reply = ASSERT_RESULT(CreateTabletSnapshot(leader, tablet_id, snapshot_id));
  ASSERT_TRUE(reply.has_error());
  ASSERT_NE(reply.error().code(), tserver::TabletServerErrorPB::TABLET_NOT_FOUND);
  ASSERT_TRUE(StatusFromPB(reply.error().status()).IsTryAgain()) << reply.DebugString();
  auto cleanup = ScopeExit([&] { workload.StopAndJoin(); });
  workload.Start();
  workload.WaitInserted(100);
  workload.StopAndJoin();
  auto leader_peer = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
  ASSERT_FALSE(leader_peer->tablet_metadata()->fs_manager()->env()->FileExists(JoinPathSegments(
      leader_peer->tablet_metadata()->snapshots_dir(), snapshot_id.ToString())));
  // Permanent deletion deliberately prevents remote bootstrap; remove the test table before
  // the fixture's cluster-wide health verification rather than trying to resurrect this replica.
  ASSERT_OK(client_->DeleteTable(kTableName, /* wait = */ true));
}

// Verifies that snapshot deletion completes once the snapshot directory is tombstoned, without
// waiting for physical cleanup, and that the tombstones are cleaned up once cleanup is unpaused.
TEST_F(SnapshotTest, DeleteSnapshotTombstoneCompletedBeforePhysicalCleanup) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = true;
  auto workload = SetupWorkload();
  const auto snapshot_id = CreateSnapshot();
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_after_tombstoning_snapshot) = true;
  TestThreadHolder delete_thread_holder;
  Status delete_status;
  std::atomic<bool> delete_finished = false;
  delete_thread_holder.AddThreadFunctor([&] {
    delete_status = DeleteSnapshotAndWait(snapshot_id);
    delete_finished.store(true, std::memory_order_release);
  });
  auto unblock_deletion = ScopeExit([&] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_after_tombstoning_snapshot) = false;
    delete_thread_holder.JoinAll();
  });

  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    MiniTabletServer* const ts = cluster_->mini_tablet_server(i);
    for (const auto& tablet_peer : ts->server()->tablet_manager()->GetTabletPeers()) {
      const auto top_snapshots_dir = tablet_peer->tablet_metadata()->snapshots_dir();
      const auto snapshot_dir = JoinPathSegments(top_snapshots_dir, snapshot_id.ToString());
      auto* const env = tablet_peer->tablet_metadata()->fs_manager()->env();
      ASSERT_OK(WaitFor([&] {
        if (env->FileExists(snapshot_dir)) {
          return false;
        }
        const auto children = env->GetChildren(top_snapshots_dir, ExcludeDots::kTrue);
        if (!children.ok()) {
          return false;
        }
        return std::any_of(children->begin(), children->end(), [&](const auto& child) {
          return child.starts_with(snapshot_id.ToString()) &&
                 tablet::TabletSnapshots::IsDeletedSnapshotDir(child);
        });
      }, 15s, Format("Wait for snapshot $0 to be tombstoned", snapshot_id)));
    }
  }

  // Raft apply is complete while the bounded cleanup workers are paused. This is the externally
  // visible best-effort contract: physical deletion must not hold up deleting the snapshot.
  ASSERT_OK(WaitFor(
      [&] { return delete_finished.load(std::memory_order_acquire); }, 15s,
      "Wait for logical snapshot deletion to complete"));
  ASSERT_OK(delete_status);

  workload.Start();
  workload.WaitInserted(100);
  workload.StopAndJoin();
  ASSERT_GE(workload.rows_inserted(), 100);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_after_tombstoning_snapshot) = false;
  delete_thread_holder.JoinAll();

  // Close the loop: with physical cleanup unpaused, both the active snapshot directory and its
  // tombstone are removed.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    MiniTabletServer* const ts = cluster_->mini_tablet_server(i);
    for (const auto& tablet_peer : ts->server()->tablet_manager()->GetTabletPeers()) {
      const auto top_snapshots_dir = tablet_peer->tablet_metadata()->snapshots_dir();
      const auto snapshot_dir = JoinPathSegments(top_snapshots_dir, snapshot_id.ToString());
      auto* const env = tablet_peer->tablet_metadata()->fs_manager()->env();
      ASSERT_OK(WaitFor([&] {
        if (env->FileExists(snapshot_dir)) {
          return false;
        }
        const auto children = env->GetChildren(top_snapshots_dir, ExcludeDots::kTrue);
        if (!children.ok()) {
          return false;
        }
        return std::none_of(children->begin(), children->end(), [&](const auto& child) {
          return child.starts_with(snapshot_id.ToString());
        });
      }, 15s, Format("Wait for snapshot $0 tombstones to be cleaned up", snapshot_id)));
    }
  }
}

// DELETE_ON_TABLET does not record itself in the flushed frontier, so a tserver that goes down
// with the delete still unflushed replays it on bootstrap. The replay must be a no-op, and the
// writes applied around the delete must survive.
TEST_F(SnapshotTest, UnflushedDeleteReplayedOnRestart) {
  const auto kTimeout = 30s * kTimeMultiplier;

  auto workload = SetupWorkload();
  workload.Start();
  workload.WaitInserted(100);
  workload.StopAndJoin();

  // CREATE_ON_TABLET flushes and records itself in the frontier, so everything that follows it
  // in the log stays above the frontier until the next flush.
  const auto snapshot_id = CreateSnapshot();
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));
  workload.Start();
  workload.WaitInserted(200);
  workload.StopAndJoin();
  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  const auto rows_inserted = workload.rows_inserted();

  auto peers =
      ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
  for (const auto& peer : peers) {
    const auto snapshot_dir =
        JoinPathSegments(peer->tablet_metadata()->snapshots_dir(), snapshot_id.ToString());
    auto* const env = peer->tablet_metadata()->fs_manager()->env();
    ASSERT_OK(WaitFor(
        [&] { return !env->FileExists(snapshot_dir); }, kTimeout,
        Format("Wait for snapshot $0 to be deleted on $1", snapshot_id, peer->LogPrefix())));
    // The delete is applied, so it is the latest op in the log, and the log is ahead of the
    // flushed frontier: bootstrap will replay it.
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    const auto flushed_op_id = docdb::MaxPersistentOpIdForDb(
        tablet->regular_db(), /* invalid_if_no_new_data = */ false,
        storage::IncludeMemTableWithoutEntries::kTrue);
    const auto last_op_id = peer->GetLatestLogEntryOpId();
    LOG(INFO) << peer->LogPrefix() << "flushed op id: " << flushed_op_id
              << ", last log op id: " << last_op_id;
    ASSERT_LT(flushed_op_id.index, last_op_id.index);
  }
  peers.clear();

  // Lose the memtables with the restart, so bootstrap has to replay the writes and the delete.
  // Nothing flushes during the first restart either, so the second one replays them again.
  const auto flush_rocksdb_on_shutdown = FLAGS_flush_rocksdb_on_shutdown;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_flush_rocksdb_on_shutdown) = false;
  auto restore_flush_on_shutdown = ScopeExit([flush_rocksdb_on_shutdown] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_flush_rocksdb_on_shutdown) = flush_rocksdb_on_shutdown;
  });
  for (int restart = 0; restart < 2; ++restart) {
    ASSERT_OK(cluster_->RestartSync());
    ASSERT_OK(WaitAllReplicasReady(cluster_.get(), kTimeout));
    peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), kTableName.table_name()));
    for (const auto& peer : peers) {
      const auto top_snapshots_dir = peer->tablet_metadata()->snapshots_dir();
      const auto children = ASSERT_RESULT(
          peer->tablet_metadata()->fs_manager()->env()->GetChildren(
              top_snapshots_dir, ExcludeDots::kTrue));
      for (const auto& child : children) {
        ASSERT_FALSE(child.starts_with(snapshot_id.ToString()))
            << peer->LogPrefix() << "unexpected " << child << " in " << top_snapshots_dir;
      }
    }
    peers.clear();

    ClusterVerifier cluster_verifier(cluster_.get());
    cluster_verifier.SetVerificationTimeout(kTimeout);
    ASSERT_NO_FATALS(cluster_verifier.CheckCluster());
    ASSERT_NO_FATALS(cluster_verifier.CheckRowCount(
        kTableName, ClusterVerifier::EXACTLY, rows_inserted));
  }
}

// Tests that a non-imported snapshot hides a table that is dropped subsequently.
TEST_F(SnapshotTest, HideTablesCoveredBySnapshot) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  auto workload = SetupWorkload(); // Used to create table

  // Get the table id.
  auto master_leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto table = master_leader->catalog_manager_impl().GetTableInfoFromNamespaceNameAndTableName(
      workload.table_name().namespace_type(), workload.table_name().namespace_name(),
      workload.table_name().table_name());

  // Create Snapshot.
  const auto snapshot_id = CreateSnapshot();

  // Verify the snapshot covers tablets on the master.
  ASSERT_OK(SnapshotCoversTablets(snapshot_id, table->id()));
  // Even after restart the cover should be present.
  ASSERT_OK(cluster_->RestartSync());
  ASSERT_OK(SnapshotCoversTablets(snapshot_id, table->id()));

  // Drop table.
  ASSERT_OK(client_->DeleteTable(workload.table_name(), true));

  // Verify table is hidden on the masters as well as tservers.
  ASSERT_OK(TableHidden(table->id()));
  // Even after restart the table should remain hidden.
  ASSERT_OK(cluster_->RestartSync());
  ASSERT_OK(TableHidden(table->id()));
  // Delete the snapshot and verify that the table gets eventually deleted.
  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  // The cover should be removed.
  ASSERT_NOK(SnapshotCoversTablets(snapshot_id, table->id()));
  ASSERT_OK(WaitFor(
      std::bind(&SnapshotTest::IsTableDropped, this, table->id()), 120s, "IsTableDropped"));
}

TEST_F(SnapshotTest, CleanupHiddenTabletsInTabletIdOrder) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  const vector<YBTableName> table_names = {
      kTableName,
      YBTableName(YQL_DATABASE_CQL, kTableName.namespace_name(), "snapshot_test_table_2"),
  };
  for (const auto& table_name : table_names) {
    auto workload = CreateDefaultWorkload();
    workload.set_table_name(table_name);
    workload.set_num_tablets(1);
    workload.Setup();
  }

  struct TableData {
    YBTableName name;
    TableId id;
    TabletId tablet_id;
  };
  vector<TableData> tables;
  auto master_leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  for (const auto& table_name : table_names) {
    auto table = master_leader->catalog_manager_impl().GetTableInfoFromNamespaceNameAndTableName(
        table_name.namespace_type(), table_name.namespace_name(), table_name.table_name());
    ASSERT_NE(table, nullptr);
    auto tablets = ASSERT_RESULT(table->GetTabletsIncludeInactive());
    ASSERT_EQ(tablets.size(), 1);
    tables.push_back({table_name, table->id(), tablets.front()->tablet_id()});
  }

  const auto snapshot_id = CreateSnapshot(table_names);
  for (const auto& table : tables) {
    ASSERT_OK(SnapshotCoversTablets(snapshot_id, table.id));
  }

  std::sort(tables.begin(), tables.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.tablet_id > rhs.tablet_id;
  });
  for (const auto& table : tables) {
    ASSERT_OK(client_->DeleteTable(table.name, true));
    ASSERT_OK(TableHidden(table.id));
  }

  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  for (const auto& table : tables) {
    ASSERT_OK(WaitFor(
        std::bind(&SnapshotTest::IsTableDropped, this, table.id), 120s,
        Format("IsTableDropped: $0", table.id)));
  }
}

TEST_F(SnapshotTest, ImportedSnapshotsDoNotBlockCleanup) {
  auto workload = SetupWorkload(); // Used to create table.

  // Get the table id.
  auto master_leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto table = master_leader->catalog_manager_impl().GetTableInfoFromNamespaceNameAndTableName(
      workload.table_name().namespace_type(), workload.table_name().namespace_name(),
      workload.table_name().table_name());

  // Create imported snapshot.
  const auto snapshot_id = CreateSnapshot(-1 /* retention_duration_hours */, true /* imported */);

  // Verify the snapshot does not cover the tablets.
  ASSERT_NOK(SnapshotCoversTablets(snapshot_id, table->id()));
  // The snapshot should not cover the tablets after a restart either.
  ASSERT_OK(cluster_->RestartSync());
  ASSERT_NOK(SnapshotCoversTablets(snapshot_id, table->id()));

  // Drop table and verify table is dropped, not hidden.
  ASSERT_OK(client_->DeleteTable(workload.table_name(), true /* wait */));
  ASSERT_OK(WaitFor(
      std::bind(&SnapshotTest::IsTableDropped, this, table->id()), 120s,
      "Timed out waiting for table to be dropped"));
}

YB_STRONGLY_TYPED_BOOL(Imported);
class SnapshotTestImported : public SnapshotTest, public testing::WithParamInterface<Imported> {};
INSTANTIATE_TEST_SUITE_P(
    , SnapshotTestImported, ::testing::Values(Imported::kTrue, Imported::kFalse));

// Tests that snapshot TTL field is set in snapshots.
TEST_P(SnapshotTestImported, SnapshotTtlBasic) {
  SetupWorkload();
  auto snapshot_id = CreateSnapshot(5 /* retention_duration_hours */, GetParam() /* imported */);
  auto expiry_equals_cb = [this](const TxnSnapshotId& snapshot_id, int32_t expiry_hrs) -> Status {
    ListSnapshotsRequestPB list_req;
    ListSnapshotsResponsePB list_resp;
    list_req.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());

    RETURN_NOT_OK(proxy_backup_->ListSnapshots(
        list_req, &list_resp, ResetAndGetController()));
    if (list_resp.snapshots_size() != 1) {
      return STATUS(IllegalState, "Expect only one snapshot of a given id");
    }
    if (list_resp.snapshots(0).entry().retention_duration_hours() != expiry_hrs) {
      return STATUS(IllegalState, "Ttl in snapshot metadata is not equal to set expiry");
    }
    return Status::OK();
  };
  ASSERT_OK(expiry_equals_cb(snapshot_id, 5));
  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_default_snapshot_retention_hours) = 12;
  // Default value controlled by gflag should be set.
  snapshot_id = CreateSnapshot(
      std::nullopt /* retention_duration_hours */, GetParam() /* imported */);
  ASSERT_OK(expiry_equals_cb(snapshot_id, FLAGS_default_snapshot_retention_hours));
}

// Tests that snapshot TTL is honoured and that snapshots get expired.
TEST_P(SnapshotTestImported, SnapshotTtl) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  // To speed up tests.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_treat_hours_as_milliseconds_for_snapshot_expiry) = true;
  SetupWorkload();
  // This will actually be treated as 1000 ms instead of 1000 hours due to the flag.
  const auto snapshot_id =
      CreateSnapshot(1000 /* retention_duration_hours */, GetParam() /* imported */);
  // Give three cycles to the snapshot coordinator to cleanup the snapshot.
  ASSERT_OK(WaitForSnapshotOpDone(
      "IsSnapshotDeleted", snapshot_id,
      MonoDelta::FromMilliseconds(FLAGS_snapshot_coordinator_poll_interval_ms * 3)));
}

TEST_P(SnapshotTestImported, SnapshotTtlWithRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  // To speed up tests.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_treat_hours_as_milliseconds_for_snapshot_expiry) = true;
  SetupWorkload();
  // This will actually be treated as 5000 ms instead of 5000 hours due to the flag.
  const auto snapshot_id =
      CreateSnapshot(5000 /* retention_duration_hours */, GetParam() /* imported */);
  // Restart.
  ASSERT_OK(cluster_->RestartSync());
  // Give four cycles to the snapshot coordinator to cleanup the snapshot.
  ASSERT_OK(WaitForSnapshotOpDone(
      "IsSnapshotDeleted", snapshot_id,
      MonoDelta::FromMilliseconds(FLAGS_snapshot_coordinator_poll_interval_ms * 4)));
}

// Test that snapshots with retention_duration_hours = -1 are not cleaned up.
TEST_F(SnapshotTest, InfiniteRetentionDuration) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_treat_hours_as_milliseconds_for_snapshot_expiry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_default_snapshot_retention_hours) = 1;

  SetupWorkload();
  const auto snapshot_id = CreateSnapshot(-1 /* retention_duration_hours */, Imported::kFalse);
  // Give three cycles to the snapshot coordinator to try to clean up the snapshot.
  ASSERT_NOK(WaitForSnapshotOpDone(
      "IsSnapshotDeleted", snapshot_id,
      MonoDelta::FromMilliseconds(FLAGS_snapshot_coordinator_poll_interval_ms * 3)));
}

// Tests that deleted objects are eventually cleaned up even if the client
// fails to invoke delete snapshot.
TEST_F(SnapshotTest, EventuallyDeleteTablesCoveredBySnapshot) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 500;
  // To speed up tests.
  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_treat_hours_as_milliseconds_for_snapshot_expiry) = true;

  auto workload = SetupWorkload(); // Used to create table

  // Get the table id.
  auto master_leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto table = master_leader->catalog_manager_impl().GetTableInfoFromNamespaceNameAndTableName(
      workload.table_name().namespace_type(), workload.table_name().namespace_name(),
      workload.table_name().table_name());

  // This will actually be treated as 1000 ms instead of 1000 hours due to the flag.
  CreateSnapshot(1000 /* retention_duration_hours */);

  // Drop table.
  ASSERT_OK(client_->DeleteTable(workload.table_name(), true));
  ASSERT_OK(WaitFor(
      std::bind(&SnapshotTest::IsTableDropped, this, table->id()), 120s, "IsTableDropped"));
}

TEST_F(SnapshotTest, RestoreSnapshot) {
  TestYcqlWorkload workload = SetupWorkload();
  workload.Start();

  workload.WaitInserted(100);

  ASSERT_OK(CheckAllSnapshots({}));

  int64_t min_inserted = workload.rows_inserted();
  // Check CreateSnapshot().
  const auto snapshot_id = CreateSnapshot();
  int64_t max_inserted = workload.rows_inserted();

  workload.WaitInserted(max_inserted + 100);

  workload.StopAndJoin();

  // Check RestoreSnapshot().
  TxnSnapshotRestorationId restoration_id = TxnSnapshotRestorationId::Nil();
  {
    RestoreSnapshotRequestPB req;
    RestoreSnapshotResponsePB resp;
    req.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());

    // Check the request.
    ASSERT_OK(proxy_backup_->RestoreSnapshot(req, &resp, ResetAndGetController()));

    // Check the response.
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
    ASSERT_TRUE(resp.has_restoration_id());
    restoration_id = TryFullyDecodeTxnSnapshotRestorationId(resp.restoration_id());
    LOG(INFO) << "Started snapshot restoring: ID=" << snapshot_id
              << " Restoration ID=" << restoration_id;
  }

  // Check the snapshot restoring is complete.
  ASSERT_OK(WaitForSnapshotRestorationDone(restoration_id));

  ASSERT_OK(CheckAllSnapshots({{ snapshot_id, SysSnapshotEntryPB::COMPLETE }}));

  client::TableHandle table;
  ASSERT_OK(table.Open(kTableName, client_.get()));
  int64_t inserted_before_min = 0;
  for (const auto& row : client::TableRange(table)) {
    auto key = row.column(0).int32_value();
    ASSERT_LE(key, max_inserted);
    ASSERT_GE(key, 1);
    if (key <= min_inserted) {
      ++inserted_before_min;
    }
  }
  ASSERT_EQ(inserted_before_min, min_inserted);
}

TEST_F(SnapshotTest, SnapshotRemoteBootstrap) {
  auto* const ts0 = cluster_->mini_tablet_server(0);

  // Shutdown one node, so remote bootstrap will be required after its start.
  ts0->Shutdown();
  auto se = ScopeExit([ts0] {
    // Restart the node in the end, because we need to perform table deletion, etc.
    LOG(INFO) << "Restarting the stopped tserver";
    ASSERT_OK(ts0->RestartStoppedServer());
    ASSERT_OK(ts0->WaitStarted());
  });

  TxnSnapshotId snapshot_id = TxnSnapshotId::Nil();
  {
    LOG(INFO) << "Setting up workload";
    TestYcqlWorkload workload = SetupWorkload();
    workload.Start();
    auto se = ScopeExit([&workload] {
      LOG(INFO) << "Stopping workload";
      workload.StopAndJoin();
    });
    LOG(INFO) << "Waiting for data to be inserted";
    workload.WaitInserted(1000);

    LOG(INFO) << "Creating snapshot";
    snapshot_id = CreateSnapshot();

    LOG(INFO) << "Wait to make sure that we would need remote bootstrap";
    std::this_thread::sleep_for(std::chrono::seconds(FLAGS_log_min_seconds_to_retain) * 1.1);

    // Workload will stop here at the latest.
  }

  // Flushing tablets for all tablet servers except for the one that we stopped.
  for (size_t i = 1; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->mini_tablet_server(i)->FlushTablets());
  }

  ASSERT_OK(cluster_->CleanTabletLogs());
  const MonoDelta kTimeout = 20s * kTimeMultiplier;
  ASSERT_OK(ts0->Start());
  // Get the map of tserverdetails and the set of all_tablet_ids in order to use them
  // for ts0 to catch up with the rest of replicas after remote bootstrapping
  auto leader_master = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  master::MasterClusterProxy master_proxy(&client->proxy_cache(), leader_master->bound_rpc_addr());
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(master_proxy, &client->proxy_cache()));
  std::set<TabletId> all_tablet_ids = itest::GetClusterTabletIds(cluster_.get());
  // wait for all replicas of ts0 to be bootstrapped and catch up
  for (auto tablet_id : all_tablet_ids) {
    ASSERT_OK(WaitForAllPeersToCatchup(tablet_id, TServerDetailsVector(ts_map), kTimeout));
  }
  ASSERT_NO_FATALS(VerifySnapshotFiles(snapshot_id));
}

TEST_F(SnapshotTest, ImportSnapshotMeta) {
  TestYcqlWorkload workload = SetupWorkload();
  workload.Start();
  workload.WaitInserted(100);

  ASSERT_OK(CheckAllSnapshots({}));

  Result<bool> result_exist = client_->TableExists(kTableName);
  ASSERT_OK(result_exist);
  ASSERT_TRUE(result_exist.get());

  // Check CreateSnapshot().
  const auto snapshot_id = CreateSnapshot();

  workload.StopAndJoin();

  // Check the snapshot creating is complete.
  ASSERT_OK(WaitForSnapshotOpDone("IsCreateSnapshotDone", snapshot_id));

  ASSERT_OK(CheckAllSnapshots({{ snapshot_id, SysSnapshotEntryPB::COMPLETE }}));

  ListSnapshotsRequestPB list_req;
  ListSnapshotsResponsePB list_resp;
  list_req.set_snapshot_id(snapshot_id.AsSlice().ToBuffer());
  list_req.set_prepare_for_backup(true);
  ASSERT_OK(proxy_backup_->ListSnapshots(list_req, &list_resp, ResetAndGetController()));
  LOG(INFO) << "Requested available snapshots.";
  SCOPED_TRACE(list_resp.DebugString());
  ASSERT_FALSE(list_resp.has_error());

  ASSERT_EQ(list_resp.snapshots_size(), 1);
  const SnapshotInfoPB& snapshot = list_resp.snapshots(0);

  // Get snapshot items names.
  int old_table_num_tablets = 0;
  string old_table_name, old_namespace_name;

  for (const BackupRowEntryPB& backup_entry : snapshot.backup_entries()) {
    const SysRowEntry& entry = backup_entry.entry();
    switch (entry.type()) {
      case SysRowEntryType::NAMESPACE: { // Get NAMESPACE name.
        SysNamespaceEntryPB meta;
        const string& data = entry.data();
        ASSERT_OK(pb_util::ParseFromArray(&meta, to_uchar_ptr(data.data()), data.size()));
        ASSERT_TRUE(old_namespace_name.empty()); // One namespace allowed.
        old_namespace_name = meta.name();
        break;
      }
      case SysRowEntryType::TABLE: { // Recreate TABLE.
        SysTablesEntryPB meta;
        const string& data = entry.data();
        ASSERT_OK(pb_util::ParseFromArray(&meta, to_uchar_ptr(data.data()), data.size()));
        ASSERT_TRUE(old_table_name.empty()); // One table allowed.
        old_table_name = meta.name();
        break;
      }
      case SysRowEntryType::TABLET:
        old_table_num_tablets += 1;
        break;
      default:
        ASSERT_OK(STATUS_FORMAT(
            IllegalState, "Unexpected snapshot entry type $0", entry.type()));
    }
  }

  LOG(INFO) << "Deleting table & namespace: " << kTableName.ToString();
  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  ASSERT_OK(client_->DeleteTable(kTableName));
  ASSERT_OK(client_->DeleteNamespace(kTableName.namespace_name()));

  result_exist = client_->TableExists(kTableName);
  ASSERT_OK(result_exist);
  ASSERT_FALSE(result_exist.get());

  result_exist = client_->NamespaceExists(kTableName.namespace_name());
  ASSERT_OK(result_exist);
  ASSERT_FALSE(result_exist.get());

  // Check ImportSnapshotMeta().
  {
    ImportSnapshotMetaRequestPB req;
    ImportSnapshotMetaResponsePB resp;
    *req.mutable_snapshot() = snapshot;

    // Check the request.
    ASSERT_OK(proxy_backup_->ImportSnapshotMeta(req, &resp, ResetAndGetController()));

    // Check the response.
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
    LOG(INFO) << "Imported snapshot: ID=" << snapshot_id << ". ID map:";

    const RepeatedPtrField<ImportSnapshotMetaResponsePB_TableMetaPB>& tables_meta =
        resp.tables_meta();

    for (int i = 0; i < tables_meta.size(); ++i) {
      const ImportSnapshotMetaResponsePB_TableMetaPB& table_meta = tables_meta.Get(i);

      const IdPairPB& ns_pair = table_meta.namespace_ids();
      LOG(INFO) << "Keyspace: " << ns_pair.old_id() << " -> " << ns_pair.new_id();
      ASSERT_NE(ns_pair.old_id(), ns_pair.new_id());

      const string new_namespace_name = cluster_->mini_master()->catalog_manager().
          GetNamespaceName(ns_pair.new_id());
      ASSERT_EQ(old_namespace_name, new_namespace_name);

      const IdPairPB& table_pair = table_meta.table_ids();
      LOG(INFO) << "Table: " << table_pair.old_id() << " -> " << table_pair.new_id();
      ASSERT_NE(table_pair.old_id(), table_pair.new_id());
      scoped_refptr<TableInfo> info = cluster_->mini_master()->catalog_manager().
          GetTableInfo(table_pair.new_id());
      ASSERT_EQ(old_table_name, info->name());
      auto tablets = ASSERT_RESULT(info->GetTablets());
      ASSERT_EQ(old_table_num_tablets, tablets.size());

      const RepeatedPtrField<IdPairPB>& tablets_map = table_meta.tablets_ids();
      for (int j = 0; j < tablets_map.size(); ++j) {
        const IdPairPB& pair = tablets_map.Get(j);
        LOG(INFO) << "Tablet " << j << ": " << pair.old_id() << " -> " << pair.new_id();
        ASSERT_NE(pair.old_id(), pair.new_id());
      }
    }
  }

  // Check imported table creating is complete.
  ASSERT_OK(WaitForCreateTableDone(kTableName));

  result_exist = client_->TableExists(kTableName);
  ASSERT_OK(result_exist);
  ASSERT_TRUE(result_exist.get());

  result_exist = client_->NamespaceExists(kTableName.namespace_name());
  ASSERT_OK(result_exist);
  ASSERT_TRUE(result_exist.get());

  LOG(INFO) << "Test ImportSnapshotMeta finished.";
}

TEST_F(SnapshotTest, RescheduleOperationsForExpiredSnapshot) {
  // Regression test for GitHub issue #25628. Checks that we resend delete snapshot RPCs for expired
  // snapshots, even if they are already marked as DELETING.

  const auto kSnapshotRetentionMs = 2000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_unresponsive_ts_rpc_retry_limit) = 1; // speed up test
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_treat_hours_as_milliseconds_for_snapshot_expiry) = true;
  SetupWorkload(); // Used to create table

  const auto snapshot_id = CreateSnapshot(kSnapshotRetentionMs);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tserver_snapshot_op) = true;
  ASSERT_OK(WaitFor([&]() {
    return CheckAllSnapshots({{snapshot_id, SysSnapshotEntryPB::DELETING}}).ok();
  }, 30s * kTimeMultiplier, "Wait for snapshot to be marked as DELETING"));
  LOG(INFO) << "Sleeping until snapshot deletion task has a chance to run and fail";
  SleepFor(1s * kTimeMultiplier);

  // Wait for the snapshot to be DELETED.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_tserver_snapshot_op) = false;
  ASSERT_OK(WaitForSnapshotOpDone("IsSnapshotDeleted", snapshot_id));
}

class RestoreAndDeleteValidationTest : public SnapshotTest {
 public:
  TxnSnapshotId CreateTableAndSnapshotDuringWrites(int insertions = 100) {
    auto workload = CreateDefaultWorkload();
    workload.Setup();
    workload.Start();
    workload.WaitInserted(insertions);
    const auto snapshot_id = CreateSnapshot();
    int64_t max_inserted = workload.rows_inserted();
    workload.WaitInserted(max_inserted + insertions);
    workload.StopAndJoin();
    return snapshot_id;
  }
};

TEST_F(RestoreAndDeleteValidationTest, DeleteDuringRestore) {
  auto snapshot_id = CreateTableAndSnapshotDuringWrites();
  // Pause before sending tablet restore ops to tservers.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_issuing_tserver_snapshot_requests) = true;
  TxnSnapshotRestorationId restoration_id = ASSERT_RESULT(RestoreSnapshot(snapshot_id));
  auto s = DeleteSnapshot(snapshot_id);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_issuing_tserver_snapshot_requests) = false;
  ASSERT_TRUE(s.IsInvalidArgument())
      << "Expected invalid argument from deleting snapshot, instead got: " << s;
  ASSERT_STR_CONTAINS(s.ToString(), Format("restoration $0 is in progress", restoration_id));
  ASSERT_OK(WaitForSnapshotRestorationDone(restoration_id));
}

TEST_F(RestoreAndDeleteValidationTest, DeleteAfterRestore) {
  auto snapshot_id = CreateTableAndSnapshotDuringWrites();
  TxnSnapshotRestorationId restoration_id = ASSERT_RESULT(RestoreSnapshot(snapshot_id));
  ASSERT_OK(WaitForSnapshotRestorationDone(restoration_id));
  // Should be able to delete the snapshot now that the restore is complete.
  ASSERT_OK(DeleteSnapshot(snapshot_id));
}

TEST_F(RestoreAndDeleteValidationTest, RestoreDuringDelete) {
  auto snapshot_id = CreateTableAndSnapshotDuringWrites();
  // Pause before sending tablet deletion ops to tservers.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_issuing_tserver_snapshot_requests) = true;
  ASSERT_OK(DeleteSnapshot(snapshot_id));
  auto result = RestoreSnapshot(snapshot_id);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_issuing_tserver_snapshot_requests) = false;
  ASSERT_TRUE(!result.ok() && result.status().IsIllegalState())
      << "Expected illegal state from restoring deleted snapshot, instead got: "
      << (!result.ok() ? result.status() : Status::OK());
  ASSERT_STR_CONTAINS(result.status().ToString(), "The snapshot has started deleting");
}

TEST_F(RestoreAndDeleteValidationTest, RestoreAfterDelete) {
  auto snapshot_id = CreateTableAndSnapshotDuringWrites();
  ASSERT_OK(DeleteSnapshotAndWait(snapshot_id));
  auto result = RestoreSnapshot(snapshot_id);
  ASSERT_TRUE(!result.ok() && result.status().IsIllegalState())
      << "Expected illegal state from restoring deleted snapshot, instead got: "
      << (!result.ok() ? result.status() : Status::OK());
}

namespace {

template <typename ExternalDaemonType>
Status RestartIfNotAlive(ExternalDaemonType* daemon, const std::string& log_prefix) {
  if (daemon->IsProcessAlive()) {
    return Status::OK();
  }
  LOG(INFO) << log_prefix << "restarting " << daemon->id() << "...";
  return daemon->Restart();
}

} // namespace

TEST_F_EX(SnapshotTest, CrashAfterFlushedFrontierSaved, SnapshotExternalMiniClusterTest) {
  constexpr auto kNumIters = 30;
  constexpr auto kTimeout = 10s * kTimeMultiplier;

  client::SnapshotTestUtil snapshot_util;
  auto client = ASSERT_RESULT(snapshot_util.InitWithCluster(cluster_.get()));

  TestYcqlWorkload workload = SetupWorkload();

  client::TableHandle table;
  ASSERT_OK(table.Open(kTableName, client.get()));

  const auto leader_master_rpc_addr = ASSERT_RESULT(cluster_->GetLeaderMasterBoundRpcAddr());
  master::MasterClusterProxy master_proxy(&client->proxy_cache(), leader_master_rpc_addr);

  auto* const ts1 = cluster_->tablet_server(0);

  auto tablet_ids = ASSERT_RESULT(cluster_->GetTabletIds(ts1));

  for (int iter = 0; iter < kNumIters; ++iter) {
    const auto log_prefix = Format("Iteration $0: ", iter);
    ASSERT_OK(ts1->FlushTablets({}));

    const auto rows_inserted = workload.rows_inserted();
    LOG(INFO) << log_prefix << "writing more data";
    workload.Start();
    workload.WaitInserted(rows_inserted + 100);
    workload.Stop();

    // CREATE_ON_TABLET is the snapshot operation that still records itself in the flushed frontier
    // (DELETE_ON_TABLET no longer does), so the crash is injected right after the create saves it.
    // Create flushes before that update, so this no longer checks that ModifyFlushedFrontier
    // flushes before stamping (#26910); TabletSnapshotsTest covers that directly. It still checks
    // recovery from a crash between the frontier save and the reply to the master: bootstrap skips
    // the create, the master retries it, and the rows written before it survive.
    LOG(INFO) << log_prefix << "paused workload, starting snapshot creation";
    constexpr auto kCrashProbabilityFlagName =
        "TEST_simulated_crash_after_modify_flushed_frontier_probability";
    ASSERT_OK(cluster_->SetFlag(ts1, kCrashProbabilityFlagName, "0.3"));
    const auto snapshot_id = ASSERT_RESULT(snapshot_util.StartSnapshot(table));
    LOG(INFO) << log_prefix << "snapshot creation started";

    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          auto state = VERIFY_RESULT(snapshot_util.SnapshotState(snapshot_id));
          if (state == SysSnapshotEntryPB::COMPLETE) {
            return true;
          }
          YB_LOG_EVERY_N_SECS(INFO, 1)
              << log_prefix << "snapshot state: " << SysSnapshotEntryPB_State_Name(state);
          RETURN_NOT_OK(RestartIfNotAlive(ts1, log_prefix));
          return false;
        },
        kTimeout * 3, "Wait for snapshot creation"));
    auto status = cluster_->SetFlag(ts1, kCrashProbabilityFlagName, "0");
    // Network error is acceptable since process may crash due to injected fault.
    ASSERT_TRUE(status.ok() || status.IsNetworkError())
        << "Unexpected error when resetting " << kCrashProbabilityFlagName << " flag: " << status;

    // Give some time for process to exit in case of crash.
    SleepFor(500ms * kTimeMultiplier);

    // Wait for local bootstrap to complete and pending operations to be applied.
    // A fault injected just before the flag was reset could still be tearing the process down, so
    // restart ts1 whenever it is found dead and retry until it stays up and answers.
    auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(master_proxy, &client->proxy_cache()));
    auto* ts1_details = ts_map[ts1->uuid()].get();
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          RETURN_NOT_OK(RestartIfNotAlive(ts1, log_prefix));
          for (const auto& tablet_id : tablet_ids) {
            if (!WaitUntilTabletRunning(ts1_details, tablet_id, 2s * kTimeMultiplier).ok() ||
                !WaitForServerToBeQuiet(
                     2s * kTimeMultiplier, {ts1_details}, tablet_id,
                     /* last_logged_opid = */ nullptr, itest::MustBeCommitted::kTrue).ok()) {
              return false;
            }
          }
          return ts1->IsProcessAlive();
        },
        kTimeout * 3, log_prefix + "Wait for ts1 tablets to be running and quiet"));

    ClusterVerifier cluster_verifier(cluster_.get());
    cluster_verifier.SetVerificationTimeout(kTimeout);
    ASSERT_NO_FATALS(cluster_verifier.CheckCluster());

    ASSERT_OK(snapshot_util.DeleteSnapshot(snapshot_id));
    ASSERT_OK(snapshot_util.WaitSnapshotInState(
        snapshot_id, SysSnapshotEntryPB::DELETED, kTimeout));
  }

  workload.StopAndJoin();
}

// Followers postpone the snapshot operation until a large transaction committed before the snapshot
// hybrid time is written to regular DB. Both followers are killed meanwhile, so bootstrap replays
// the snapshot operation before apply tasks are started, and has to finish the apply.
// One follower is flushed before the kill, so its apply is loaded from regular DB, while the other
// one replays it from WAL.
TEST_F_EX(SnapshotTest, LargeTransactionApplyingOnKilledFollowers,
          SnapshotExternalMiniClusterTest) {
  constexpr int kNumKeys = 500;
  constexpr auto kTimeout = 60s * kTimeMultiplier;

  ASSERT_OK(cluster_->SetFlagOnTServers("txn_max_apply_batch_records", "5"));

  client::SnapshotTestUtil snapshot_util;
  auto client = ASSERT_RESULT(snapshot_util.InitWithCluster(cluster_.get()));
  ASSERT_OK(client->CreateNamespaceIfNotExists(
      kTableName.namespace_name(), kTableName.namespace_type()));
  client::TableHandle table;
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, /* num_tablets= */ 1, client.get(), &table, kTableName));

  TabletId tablet_id;
  std::vector<ExternalTabletServer*> followers;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    followers.clear();
    bool has_leader = false;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      auto* ts = cluster_->tablet_server(i);
      for (const auto& entry : VERIFY_RESULT(cluster_->GetTablets(ts))) {
        if (entry.table_name() != kTableName.table_name()) {
          continue;
        }
        tablet_id = entry.tablet_id();
        if (entry.is_leader()) {
          has_leader = true;
        } else {
          followers.push_back(ts);
        }
      }
    }
    return has_leader && followers.size() == 2;
  }, kTimeout, "Wait for tablet leader"));

  // Keeps followers applying the transaction much longer than the test needs to kill them.
  for (auto* ts : followers) {
    ASSERT_OK(cluster_->SetFlag(ts, "TEST_inject_sleep_before_applying_intents_ms", "200"));
  }

  server::ClockPtr clock(new server::HybridClock());
  ASSERT_OK(clock->Init());
  client::TransactionManager txn_manager(client.get(), clock, client::LocalTabletFilter());
  auto txn = std::make_shared<client::YBTransaction>(&txn_manager);
  ASSERT_OK(txn->Init(IsolationLevel::SNAPSHOT_ISOLATION));
  auto session = client->NewSession(kTimeout);
  session->SetTransaction(txn);
  for (int key = 0; key != kNumKeys; ++key) {
    ASSERT_RESULT(client::kv_table_test::WriteRow(
        &table, session, key, key, client::WriteOpType::INSERT, client::Flush::kFalse));
  }
  ASSERT_OK(session->TEST_Flush());
  ASSERT_OK(txn->CommitFuture().get());

  std::vector<std::unique_ptr<LogWaiter>> postponed;
  for (auto* ts : followers) {
    postponed.push_back(std::make_unique<LogWaiter>(ts, "Postpone applying SNAPSHOT_OP"));
  }
  auto snapshot_id = ASSERT_RESULT(snapshot_util.CreateSnapshot(table));
  for (auto& waiter : postponed) {
    ASSERT_OK(waiter->WaitFor(kTimeout));
  }
  ASSERT_OK(followers[0]->FlushTablets({tablet_id}));
  for (auto* ts : followers) {
    ts->Shutdown();
  }
  // Followers knew that the snapshot operation is committed, but their WAL might not record it.
  for (auto* ts : followers) {
    ASSERT_OK(ts->Restart(
        ExternalMiniClusterOptions::kDefaultStartCqlProxy,
        {{"TEST_play_pending_uncommitted_entries", "true"}}));
  }

  ASSERT_OK(snapshot_util.RestoreSnapshot(snapshot_id));

  // Each replica restores its own checkpoint, so replica checksums differ if one is incomplete.
  ClusterVerifier cluster_verifier(cluster_.get());
  cluster_verifier.SetVerificationTimeout(kTimeout);
  ASSERT_NO_FATALS(cluster_verifier.CheckCluster());
  ASSERT_NO_FATALS(cluster_verifier.CheckRowCount(kTableName, ClusterVerifier::EXACTLY, kNumKeys));
}

} // namespace yb
