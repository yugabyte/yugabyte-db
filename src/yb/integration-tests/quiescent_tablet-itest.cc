//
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

#include <gtest/gtest.h>

#include "yb/client/client.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/table_alterer.h"
#include "yb/client/table_handle.h"

#include "yb/consensus/log.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/casts.h"

#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/yb_table_test_base.h"

#include "yb/master/master.h"
#include "yb/master/mini_master.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/path_util.h"
#include "yb/util/power_loss_env.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

DECLARE_bool(allow_encryption_at_rest);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_quiescent_tablets);
DECLARE_bool(remote_bootstrap_from_leader_only);
DECLARE_bool(TEST_assert_remote_bootstrap_happens_from_same_zone);
DECLARE_bool(TEST_asyncrpc_finished_set_timedout);
DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_disable_flush_on_shutdown);
DECLARE_bool(TEST_simulate_abrupt_server_restart);
DECLARE_double(leader_failure_max_missed_heartbeat_periods);
DECLARE_int32(bytes_durable_wal_write_mb);
DECLARE_int32(interval_durable_wal_write_ms);
DECLARE_int32(quiescent_tablet_idle_sec);
DECLARE_int32(replication_factor);

namespace yb::integration_tests {

using namespace std::literals;

class QuiescentTabletTest : public YBTableTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_quiescent_tablet_idle_sec) = 1;
    YBTableTestBase::SetUp();
  }

  void TearDown() override {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
    YBTableTestBase::TearDown();
  }

  bool enable_ysql() override {
    return false;
  }

  int num_tablets() override {
    return 2;
  }

  void WriteRows(int begin, int end) {
    for (auto i = begin; i != end; ++i) {
      PutKeyValue(Format("key_$0", i), Format("value_$0", i));
    }
  }

  void CheckRows(size_t num_rows) {
    auto kvs = GetScanResults(client::TableRange(table_));
    ASSERT_EQ(kvs.size(), num_rows);
  }

  std::vector<tablet::TabletPeerPtr> TablePeers() {
    return ListTableActiveTabletPeers(mini_cluster(), table_->id());
  }

  Status WaitAllQuiescent(std::optional<size_t> expected_num_tablets = std::nullopt) {
    const auto num_peers = expected_num_tablets.value_or(num_tablets()) * num_tablet_servers();
    return WaitFor([this, num_peers]() -> Result<bool> {
      auto peers = TablePeers();
      if (peers.size() != num_peers) {
        return false;
      }
      for (const auto& peer : peers) {
        if (!peer->IsQuiescent()) {
          return false;
        }
      }
      return true;
    }, 30s * kTimeMultiplier, "All tablets quiescent");
  }

  // Checks that the WAL dir of each table peer has a marker and no segments. Returns the markers.
  Result<std::unordered_map<std::string, OpId>> CheckWalDirs() {
    std::unordered_map<std::string, OpId> result;
    for (const auto& peer : TablePeers()) {
      auto* log = peer->log();
      auto* env = peer->tablet_metadata()->fs_manager()->env();
      auto children = VERIFY_RESULT(env->GetChildren(log->wal_dir(), ExcludeDots::kTrue));
      for (const auto& child : children) {
        SCHECK(
            !log::IsLogFileName(child), IllegalState,
            Format("$0: segment $1 in quiescent log", peer->LogPrefix(), child));
      }
      SCHECK(
          env->FileExists(log::Log::QuiescentMarkerPath(log->wal_dir())), IllegalState,
          Format("$0: no quiescent marker", peer->LogPrefix()));
      result[peer->permanent_uuid() + peer->tablet_id()] = log->quiescent_marker_op_id();
    }
    return result;
  }

  void CountRemoteBootstraps() {
    SyncPoint::GetInstance()->SetCallBack(
        "TSTabletManager::StartRemoteBootstrap", [this](void*) { ++num_remote_bootstraps_; });
    SyncPoint::GetInstance()->EnableProcessing();
  }

  void TestRestart();
  void TestRemoteBootstrap(const TabletId& tablet_id);

  std::atomic<int> num_remote_bootstraps_{0};
};

void QuiescentTabletTest::TestRestart() {
  CountRemoteBootstraps();

  // A tablet without data and a marker must not be taken for a new tablet.
  ASSERT_OK(WaitAllQuiescent());
  ASSERT_RESULT(CheckWalDirs());
  ASSERT_NO_FATALS(RestartCluster());
  ASSERT_NO_FATALS(CheckRows(0));

  ASSERT_NO_FATALS(WriteRows(0, 100));
  ASSERT_OK(WaitAllQuiescent());
  auto markers = ASSERT_RESULT(CheckWalDirs());

  ASSERT_NO_FATALS(RestartCluster());
  ASSERT_NO_FATALS(CheckRows(100));
  ASSERT_NO_FATALS(WriteRows(100, 200));
  ASSERT_NO_FATALS(CheckRows(200));

  ASSERT_OK(WaitAllQuiescent());
  auto new_markers = ASSERT_RESULT(CheckWalDirs());
  for (const auto& [key, op_id] : markers) {
    ASSERT_GT(new_markers[key], op_id) << key;
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_abrupt_server_restart) = true;
  ASSERT_NO_FATALS(RestartCluster());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_abrupt_server_restart) = false;
  ASSERT_NO_FATALS(CheckRows(200));
  ASSERT_NO_FATALS(WriteRows(200, 300));
  ASSERT_NO_FATALS(CheckRows(300));

  ASSERT_EQ(num_remote_bootstraps_.load(), 0);
}

TEST_F(QuiescentTabletTest, Restart) {
  TestRestart();
}

class QuiescentTabletRf1Test : public QuiescentTabletTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) = 1;
    QuiescentTabletTest::SetUp();
  }

  size_t num_tablet_servers() override {
    return 1;
  }
};

TEST_F(QuiescentTabletRf1Test, Restart) {
  TestRestart();
}

// Remote bootstrap from a quiescent source carries the marker.
void QuiescentTabletTest::TestRemoteBootstrap(const TabletId& tablet_id) {
  ASSERT_NO_FATALS(WriteRows(0, 100));
  ASSERT_OK(WaitAllQuiescent());

  auto leader = ASSERT_RESULT(GetLeaderPeerForTablet(mini_cluster(), tablet_id));
  tserver::MiniTabletServer* follower_ts = nullptr;
  for (size_t i = 0; i != mini_cluster()->num_tablet_servers(); ++i) {
    auto* ts = mini_cluster()->mini_tablet_server(i);
    if (ts->server()->permanent_uuid() != leader->permanent_uuid()) {
      follower_ts = ts;
      break;
    }
  }
  ASSERT_NE(follower_ts, nullptr);

  std::optional<tserver::TabletServerErrorPB::Code> error_code;
  ASSERT_OK(follower_ts->server()->tablet_manager()->DeleteTablet(
      tablet_id, tablet::TABLET_DATA_TOMBSTONED, tablet::ShouldAbortActiveTransactions::kFalse,
      /* cas_config_opid_index_less_or_equal= */ std::nullopt,
      /* master_known_cstate= */ std::nullopt, /* hide_only= */ false,
      /* keep_data= */ false, &error_code));

  // The tombstoned replica is remote bootstrapped and becomes quiescent again.
  ASSERT_OK(WaitAllQuiescent());
  ASSERT_RESULT(CheckWalDirs());
  auto peer = ASSERT_RESULT(follower_ts->server()->tablet_manager()->GetTablet(tablet_id));
  ASSERT_EQ(
      ASSERT_RESULT(peer->shared_tablet())->TEST_DocDBDumpStr(),
      ASSERT_RESULT(leader->shared_tablet())->TEST_DocDBDumpStr());

  ASSERT_NO_FATALS(RestartCluster());
  ASSERT_NO_FATALS(CheckRows(100));
  ASSERT_NO_FATALS(WriteRows(100, 200));
  ASSERT_NO_FATALS(CheckRows(200));
}

TEST_F(QuiescentTabletTest, RemoteBootstrap) {
  TestRemoteBootstrap(TablePeers().front()->tablet_id());
}

// The first tablet server is alone in its region, and the other two share a zone.
class QuiescentTabletFollowerSourceTest : public QuiescentTabletTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_remote_bootstrap_from_leader_only) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_assert_remote_bootstrap_happens_from_same_zone) = true;
    // The check breaks the addresses that the default placement does not use.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_check_broadcast_address) = false;
    QuiescentTabletTest::SetUp();
  }

  void BeforeCreateTable() override {
    for (size_t i = 0; i != num_tablet_servers(); ++i) {
      auto* ts = mini_cluster()->mini_tablet_server(i);
      const auto location = i == 0 ? 0 : 1;
      ts->options()->SetPlacement(
          "cloud", Format("region$0", location), Format("zone$0", location));
      ASSERT_OK(ts->Restart());
    }
    // Replicas of the table get the placement that the master has when it creates the table.
    ASSERT_OK(WaitFor([this]() -> Result<bool> {
      auto* master = VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster())->master();
      for (const auto& desc : master->ts_manager()->GetAllDescriptors()) {
        if (desc->GetCloudInfo().placement_zone() == "zone") {
          return false;
        }
      }
      return true;
    }, 30s * kTimeMultiplier, "New placement registered"));
  }
};

// A follower in the destination's zone is the source. It anchors the quiescent leader's log at L.
TEST_F(QuiescentTabletFollowerSourceTest, RemoteBootstrap) {
  const auto tablet_id = TablePeers().front()->tablet_id();
  const auto leader_uuid = mini_cluster()->mini_tablet_server(0)->server()->permanent_uuid();
  ASSERT_OK(TransferLeadership(mini_cluster(), tablet_id, leader_uuid));
  TestRemoteBootstrap(tablet_id);
}

// Split children start from the marker of a quiescent parent.
TEST_F(QuiescentTabletTest, Split) {
  ASSERT_NO_FATALS(WriteRows(0, 100));
  ASSERT_OK(WaitAllQuiescent());

  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(
      mini_cluster(), TablePeers().front()->tablet_id()));
  ASSERT_OK(WaitAllQuiescent(num_tablets() + 1));
  ASSERT_RESULT(CheckWalDirs());

  ASSERT_NO_FATALS(RestartCluster());
  ASSERT_NO_FATALS(CheckRows(100));
  ASSERT_NO_FATALS(WriteRows(100, 200));
  ASSERT_NO_FATALS(CheckRows(200));
}

// A split child copies the parent's retryable requests when it opens. The parent's bootstrap state
// flush, started by the split's log rollover, can end before that copy and after the child's
// bootstrap state file is written. The child's file must still hold the requests when the quiescent
// mode deletes its WAL, or after a restart the child applies a retried write again (#39155).
TEST_F(QuiescentTabletRf1Test, YB_DEBUG_ONLY_TEST(SplitChildRetryableWrite)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = false;
  ASSERT_NO_FATALS(WriteRows(0, 100));

  // Split needs SST files. The bootstrap state files predate the retried write.
  auto peers = TablePeers();
  std::vector<OpId> committed_op_ids;
  for (const auto& peer : peers) {
    ASSERT_OK(ASSERT_RESULT(peer->shared_tablet())->Flush(
        tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
    ASSERT_OK(peer->log()->AllocateSegmentAndRollOver());
    ASSERT_OK(WaitFor(
        [&peer] { return peer->TEST_HasBootstrapStateOnDisk(); }, 10s * kTimeMultiplier,
        "Bootstrap state flushed"));
    committed_op_ids.push_back(ASSERT_RESULT(peer->GetRaftConsensus())->GetLastCommittedOpId());
  }

  SyncPoint::GetInstance()->LoadDependency({
      {"AsyncRpc::Finished:SetTimedOut:1", "QuiescentTabletRf1Test::SplitChildRetryableWrite:Lost"},
      {"QuiescentTabletRf1Test::SplitChildRetryableWrite:Retry",
       "AsyncRpc::Finished:SetTimedOut:2"},
  });
  SyncPoint::GetInstance()->EnableProcessing();

  // The write is applied, but the client gets TimedOut and retries it when released.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = true;
  Status write_status;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &write_status] {
    write_status = PutKeyValue(NewSession().get(), "key_0", "retried");
  });
  // Releases the client before thread_holder joins it.
  auto retry_se = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = false;
    TEST_SYNC_POINT("QuiescentTabletRf1Test::SplitChildRetryableWrite:Retry");
  });

  tablet::TabletPeerPtr parent;
  OpId write_op_id;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (size_t i = 0; i != peers.size(); ++i) {
      auto op_id = VERIFY_RESULT(peers[i]->GetRaftConsensus())->GetLastCommittedOpId();
      if (op_id > committed_op_ids[i]) {
        parent = peers[i];
        write_op_id = op_id;
        return true;
      }
    }
    return false;
  }, 10s * kTimeMultiplier, "Write replicated"));
  TEST_SYNC_POINT("QuiescentTabletRf1Test::SplitChildRetryableWrite:Lost");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_asyncrpc_finished_set_timedout) = false;

  SyncPoint::GetInstance()->SetCallBack(
      "TSTabletManager::OpenTablet:CopyRetryableRequestsFromParent",
      [&parent, write_op_id](void*) {
        EXPECT_OK(WaitFor([&parent, write_op_id]() -> Result<bool> {
          return VERIFY_RESULT(parent->GetRaftConsensus())
                     ->GetLastFlushedOpIdInRetryableRequests() >= write_op_id;
        }, 10s * kTimeMultiplier, "Parent bootstrap state flushed"));
      });
  const auto parent_id = parent->tablet_id();
  ASSERT_OK(InvokeSplitTabletRpcAndWaitForDataCompacted(mini_cluster(), parent_id));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = true;
  ASSERT_OK(WaitAllQuiescent(num_tablets() + 1));
  // The parent would detect the retry as a duplicate, so it must be gone. Its periodic cleanup
  // (cleanup_split_tablets_interval_sec) would delete it the same way.
  Synchronizer delete_parent;
  client_->DeleteNotServingTablet(parent_id, delete_parent.AsStdStatusCallback());
  ASSERT_OK(delete_parent.Wait());
  auto* tablet_server = mini_cluster()->mini_tablet_server(0);
  ASSERT_OK(WaitFor(
      [tablet_server, &parent_id] {
        return !tablet_server->server()->tablet_manager()->LookupTablet(parent_id);
      },
      30s * kTimeMultiplier, "Parent deleted"));
  ASSERT_OK(tablet_server->Restart());

  ASSERT_NO_FATALS(PutKeyValue("key_0", "updated"));
  TEST_SYNC_POINT("QuiescentTabletRf1Test::SplitChildRetryableWrite:Retry");
  thread_holder.JoinAll();
  ASSERT_OK(write_status);

  std::string value;
  for (auto& [key, row_value] : GetScanResults(client::TableRange(table_))) {
    if (key == "key_0") {
      value = std::move(row_value);
    }
  }
  ASSERT_EQ(value, "updated");
}

// A table that asks to keep its WAL for a time stays out of the mode.
TEST_F(QuiescentTabletTest, TableWalRetention) {
  ASSERT_OK(client_->NewTableAlterer(table_name())->SetWalRetentionSecs(3600)->Alter());
  ASSERT_NO_FATALS(WriteRows(0, 10));
  std::this_thread::sleep_for(FLAGS_quiescent_tablet_idle_sec * 3s);
  for (const auto& peer : TablePeers()) {
    ASSERT_FALSE(peer->IsQuiescent());
  }
}

// A replica that went quiescent while its WAL still holds ops overwritten by a new leader must not
// apply them on restart.
TEST_F(QuiescentTabletTest, RestartWithOverwrittenOps) {
  constexpr int kNumRows = 20;
  // Followers that reject the leader's ops miss its heartbeats, so their election timeout must
  // outlast the scaled write timeout below, or a new leader overwrites the ops first.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_failure_max_missed_heartbeat_periods) =
      10.0 * kTimeMultiplier;
  ASSERT_NO_FATALS(WriteRows(0, kNumRows));
  ASSERT_OK(WaitAllQuiescent());

  const auto tablet_id = TablePeers().front()->tablet_id();
  size_t leader_idx = 0;
  auto* leader_ts = GetLeaderForTablet(mini_cluster(), tablet_id, &leader_idx);
  ASSERT_NE(leader_ts, nullptr);
  auto leader_consensus = ASSERT_RESULT(
      ASSERT_RESULT(leader_ts->server()->tablet_manager()->GetTablet(tablet_id))
          ->GetRaftConsensus());
  const auto leader_term = leader_consensus->LeaderTerm();
  ASSERT_GT(leader_term, 0);
  std::vector<std::shared_ptr<consensus::RaftConsensus>> followers;
  for (size_t i = 0; i != num_tablet_servers(); ++i) {
    if (i == leader_idx) {
      continue;
    }
    auto peer = ASSERT_RESULT(
        mini_cluster()->mini_tablet_server(i)->server()->tablet_manager()->GetTablet(tablet_id));
    followers.push_back(ASSERT_RESULT(peer->GetRaftConsensus()));
    followers.back()->TEST_RejectMode(consensus::RejectMode::kNonEmpty);
  }

  // Each row is a separate op. The ops for the isolated tablet stay on its leader and fail.
  {
    TestThreadHolder thread_holder;
    for (int i = kNumRows; i != 2 * kNumRows; ++i) {
      thread_holder.AddThreadFunctor([this, i] {
        auto session = client_->NewSession(2s * kTimeMultiplier);
        WARN_NOT_OK(
            PutKeyValue(session.get(), Format("key_$0", i), Format("value_$0", i)), "Write failed");
      });
    }
  }
  ASSERT_GE(
      leader_consensus->GetLastReceivedOpId().index,
      leader_consensus->GetLastCommittedOpId().index + 2);
  leader_consensus.reset();

  leader_ts->Shutdown();
  for (const auto& follower : followers) {
    ASSERT_OK(LoggedWaitFor(
        [&follower, leader_term]() -> Result<bool> {
          return follower->ConsensusState(consensus::CONSENSUS_CONFIG_ACTIVE, nullptr)
                     .current_term() > leader_term;
        },
        30s * kTimeMultiplier, "Follower advances term"));
    follower->TEST_RejectMode(consensus::RejectMode::kNone);
  }
  followers.clear();

  // The old leader rejoins, its ops are overwritten, and it writes a marker at the new leader's op.
  ASSERT_OK(leader_ts->RestartStoppedServer(tserver::WaitTabletsBootstrapped::kTrue));
  auto old_leader = ASSERT_RESULT(leader_ts->server()->tablet_manager()->GetTablet(tablet_id));
  ASSERT_OK(LoggedWaitFor(
      [&old_leader, leader_term] {
        return old_leader->log()->quiescent_marker_op_id().term > leader_term;
      },
      30s * kTimeMultiplier, "Old leader writes marker"));
  old_leader.reset();
  ASSERT_OK(leader_ts->Restart(tserver::WaitTabletsBootstrapped::kTrue));

  std::vector<std::string> dumps;
  for (size_t i = 0; i != num_tablet_servers(); ++i) {
    auto peer = ASSERT_RESULT(
        mini_cluster()->mini_tablet_server(i)->server()->tablet_manager()->GetTablet(tablet_id));
    dumps.push_back(ASSERT_RESULT(peer->shared_tablet())->TEST_DocDBDumpStr());
  }
  for (size_t i = 1; i != dumps.size(); ++i) {
    ASSERT_EQ(dumps[i], dumps[0]) << "Replica " << i;
  }
}

class QuiescentTabletPowerLossTest : public QuiescentTabletTest {
 protected:
  void SetUp() override {
    auto env = std::make_unique<PowerLossEnv>();
    power_loss_env_ = env.get();
    ts_env_ = std::move(env);
    QuiescentTabletTest::SetUp();
  }

  void BeforeStartCluster() override {
    // Otherwise tablets use an encrypted env that bypasses ts_env_.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_allow_encryption_at_rest) = false;
    // Fsync WAL only when forced to: segment allocation, rollover or close.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_interval_durable_wal_write_ms) = 3600 * 1000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_bytes_durable_wal_write_mb) = 1024;
    // Long enough for the leader to lose power before its own idle check.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_quiescent_tablet_idle_sec) = kIdleSec;
  }

  // MiniCluster::Start sets the replication factor from the number of tablet servers.
  void BeforeCreateTable() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) = narrow_cast<int>(num_tablet_servers());
  }

  size_t num_tablet_servers() override {
    return 2;
  }

  int num_tablets() override {
    return 1;
  }

  static PowerLossEnv::PathFilter WalSegmentFilter(const std::string& wal_dir) {
    return [wal_dir](const std::string& path) {
      return DirName(path) == wal_dir && FsManager::IsWalSegmentFileName(BaseName(path));
    };
  }

  // Shuts ts down as a power loss would: the WAL segments in wal_dir lose their unsynced data.
  void LosePower(tserver::MiniTabletServer* ts, const std::string& wal_dir) {
    // Otherwise the server keeps its last writes and the scenario is not exercised.
    ASSERT_GT(power_loss_env_->UnsyncedBytes(WalSegmentFilter(wal_dir)), 0U);
    // Neither a shutdown flush nor the WAL close syncs the WAL.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_abrupt_server_restart) = true;
    ts->Shutdown();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_abrupt_server_restart) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = false;
    ASSERT_OK(power_loss_env_->DropUnsyncedData(WalSegmentFilter(wal_dir)));
  }

  // Once peer commits op_id, only the durability of op_id on all replicas can keep it out of the
  // quiescent mode.
  void WaitCommitted(const tablet::TabletPeerPtr& peer, const OpId& op_id) {
    auto consensus = ASSERT_RESULT(peer->GetRaftConsensus());
    ASSERT_OK(LoggedWaitFor(
        [&consensus, op_id] { return consensus->GetLastCommittedOpId() == op_id; },
        10s * kTimeMultiplier, "Committed last op"));
  }

  static constexpr int kIdleSec = 5 * kTimeMultiplier;

  PowerLossEnv* power_loss_env_ = nullptr;
};

// The leader of a tablet with 2 replicas loses power before it fsyncs its last write, and stays
// down while the follower could go quiescent. Once the leader is back, the follower must give it
// that write, so the tablet becomes available again with all acknowledged rows.
// https://github.com/yugabyte/yugabyte-db/issues/40470
TEST_F(QuiescentTabletPowerLossTest, LeaderLosesUnsyncedWrite) {
  constexpr int kNumRows = 10;
  ASSERT_NO_FATALS(WriteRows(0, kNumRows));

  const auto tablet_id = TablePeers().front()->tablet_id();
  size_t leader_idx = 0;
  auto* leader_ts = GetLeaderForTablet(mini_cluster(), tablet_id, &leader_idx);
  ASSERT_NE(leader_ts, nullptr);
  auto leader = ASSERT_RESULT(leader_ts->server()->tablet_manager()->GetTablet(tablet_id));
  const auto last_op_id = ASSERT_RESULT(leader->GetRaftConsensus())->GetLastReceivedOpId();
  const auto leader_wal_dir = leader->log()->wal_dir();
  leader.reset();

  auto* follower_ts = mini_cluster()->mini_tablet_server(1 - leader_idx);
  auto follower = ASSERT_RESULT(follower_ts->server()->tablet_manager()->GetTablet(tablet_id));
  ASSERT_NO_FATALS(WaitCommitted(follower, last_op_id));
  ASSERT_NO_FATALS(LosePower(leader_ts, leader_wal_dir));

  // Gives the follower time to go quiescent while the leader is down.
  auto follower_quiescent = WaitFor(
      [&follower] { return follower->IsQuiescent(); }, 3s * kIdleSec, "Follower quiescent");
  LOG(INFO) << "Follower quiescent while the leader is down: " << follower_quiescent;
  follower.reset();

  ASSERT_OK(leader_ts->Start());
  ASSERT_OK(LoggedWaitFor(
      [this, &tablet_id]() -> Result<bool> {
        auto leader = GetLeaderPeerForTablet(mini_cluster(), tablet_id);
        if (!leader.ok()) {
          return false;
        }
        return VERIFY_RESULT((*leader)->GetRaftConsensus())->GetLeaderState().ok();
      },
      30s * kTimeMultiplier, "Leader ready"));
  ASSERT_NO_FATALS(CheckRows(kNumRows));
  ASSERT_NO_FATALS(WriteRows(kNumRows, kNumRows + 1));
  ASSERT_NO_FATALS(CheckRows(kNumRows + 1));
}

class QuiescentTabletPowerLossRf3Test : public QuiescentTabletPowerLossTest {
 protected:
  size_t num_tablet_servers() override {
    return 3;
  }
};

// Both followers of a tablet with 3 replicas lose power before they fsync the last writes, while
// the leader could go quiescent. Once they are back, the leader must give them those writes, and
// every replica must end up with the same data, also after a follower becomes the leader.
TEST_F(QuiescentTabletPowerLossRf3Test, FollowersLoseUnsyncedWrites) {
  constexpr int kNumRows = 10;
  ASSERT_NO_FATALS(WriteRows(0, kNumRows));

  const auto tablet_id = TablePeers().front()->tablet_id();
  auto leader = ASSERT_RESULT(GetLeaderPeerForTablet(mini_cluster(), tablet_id));
  const auto last_op_id = ASSERT_RESULT(leader->GetRaftConsensus())->GetLastReceivedOpId();

  std::vector<std::pair<tserver::MiniTabletServer*, std::string>> followers;
  for (size_t i = 0; i != mini_cluster()->num_tablet_servers(); ++i) {
    auto* ts = mini_cluster()->mini_tablet_server(i);
    if (ts->server()->permanent_uuid() == leader->permanent_uuid()) {
      continue;
    }
    auto peer = ASSERT_RESULT(ts->server()->tablet_manager()->GetTablet(tablet_id));
    ASSERT_NO_FATALS(WaitCommitted(peer, last_op_id));
    followers.emplace_back(ts, peer->log()->wal_dir());
  }
  ASSERT_EQ(followers.size(), 2);
  for (const auto& [ts, wal_dir] : followers) {
    ASSERT_NO_FATALS(LosePower(ts, wal_dir));
  }

  // Gives the leader time to go quiescent while the followers are down.
  auto leader_quiescent = WaitFor(
      [&leader] { return leader->IsQuiescent(); }, 3s * kIdleSec, "Leader quiescent");
  LOG(INFO) << "Leader quiescent while the followers are down: " << leader_quiescent;

  // One at a time, so the followers cannot elect a leader that lacks the acknowledged writes.
  for (const auto& [ts, wal_dir] : followers) {
    ASSERT_OK(ts->Start());
    ASSERT_OK(WaitForTableLeaders(
        mini_cluster(), table_->id(), 30s * kTimeMultiplier, RequireLeaderIsReady::kTrue));
    ASSERT_NO_FATALS(CheckRows(kNumRows));
  }
  ASSERT_NO_FATALS(WriteRows(kNumRows, 2 * kNumRows));

  const auto new_leader_uuid = followers.front().first->server()->permanent_uuid();
  ASSERT_OK(TransferLeadership(mini_cluster(), tablet_id, new_leader_uuid));
  ASSERT_NO_FATALS(WriteRows(2 * kNumRows, 3 * kNumRows));
  ASSERT_NO_FATALS(CheckRows(3 * kNumRows));

  leader = ASSERT_RESULT(GetLeaderPeerForTablet(mini_cluster(), tablet_id));
  ASSERT_EQ(leader->permanent_uuid(), new_leader_uuid);
  const auto final_op_id = ASSERT_RESULT(leader->GetRaftConsensus())->GetLastReceivedOpId();
  const auto leader_dump = ASSERT_RESULT(leader->shared_tablet())->TEST_DocDBDumpStr();
  for (const auto& peer : TablePeers()) {
    ASSERT_NO_FATALS(WaitCommitted(peer, final_op_id));
    ASSERT_OK(LoggedWaitFor(
        [&peer, final_op_id]() -> Result<bool> {
          return VERIFY_RESULT(peer->GetRaftConsensus())->GetLastAppliedOpId() >= final_op_id;
        },
        10s * kTimeMultiplier, "Applied last op"));
    ASSERT_EQ(ASSERT_RESULT(peer->shared_tablet())->TEST_DocDBDumpStr(), leader_dump)
        << peer->LogPrefix();
  }
}

TEST_F(QuiescentTabletTest, Disabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = false;
  ASSERT_NO_FATALS(WriteRows(0, 10));
  std::this_thread::sleep_for(FLAGS_quiescent_tablet_idle_sec * 3s);
  for (const auto& peer : TablePeers()) {
    ASSERT_FALSE(peer->IsQuiescent());
    auto* env = peer->tablet_metadata()->fs_manager()->env();
    ASSERT_FALSE(env->FileExists(log::Log::QuiescentMarkerPath(peer->log()->wal_dir())));
  }
}

} // namespace yb::integration_tests
